/*
Copyright (C) 1996-1997 Id Software, Inc.

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.

*/
// r_light.c

#include "quakedef.h"
#include "r_local.h"

int	r_dlightframecount;


/*
==================
R_AnimateLight
==================
*/
void R_AnimateLight (void)
{
	int			i,j,k;
	
//
// light animations
// 'm' is normal light, 'a' is no light, 'z' is double bright
	i = (int)(cl.time*10);
	for (j=0 ; j<MAX_LIGHTSTYLES ; j++)
	{
		if (!cl_lightstyle[j].length)
		{
			d_lightstylevalue[j] = 256;
			continue;
		}
		k = i % cl_lightstyle[j].length;
		k = cl_lightstyle[j].map[k] - 'a';
		k = k*22;
		d_lightstylevalue[j] = k;
	}	
}


/*
=============================================================================

DYNAMIC LIGHTS

=============================================================================
*/

/*
=============
R_MarkLights
=============
*/
PQ_HOT void R_MarkLights (dlight_t *light, int bit, mnode_t *node)
{
	mplane_t	*splitplane;
	float		dist;
	msurface_t	*surf;
	int			i;
	
	if (node->contents < 0)
		return;

	if (node->visframe != r_visframecount)
		return;

	splitplane = node->plane;
	// Axial planes (the majority of world planes) reduce the split distance to
	// a single subtract instead of a 3-component DotProduct; bit-identical for
	// axial normals, and mirrors the fast path in R_RecursiveWorldNode.
	switch (splitplane->type)
	{
	case PLANE_X:	dist = light->origin[0] - splitplane->dist;	break;
	case PLANE_Y:	dist = light->origin[1] - splitplane->dist;	break;
	case PLANE_Z:	dist = light->origin[2] - splitplane->dist;	break;
	default:	dist = DotProduct (light->origin, splitplane->normal) - splitplane->dist;	break;
	}

	if (dist > light->radius)
	{
		R_MarkLights (light, bit, node->children[0]);
		return;
	}
	if (dist < -light->radius)
	{
		R_MarkLights (light, bit, node->children[1]);
		return;
	}
		
// mark the polygons
	surf = cl.worldmodel->surfaces + node->firstsurface;
	for (i=0 ; i<node->numsurfaces ; i++, surf++)
	{
		if (surf->dlightframe != r_dlightframecount)
		{
			surf->dlightbits = 0;
			surf->dlightframe = r_dlightframecount;
		}
		surf->dlightbits |= bit;
	}

	R_MarkLights (light, bit, node->children[0]);
	R_MarkLights (light, bit, node->children[1]);
}


/*
=============
R_PushDlights
=============
*/
void R_PushDlights (void)
{
	int		i;
	dlight_t	*l;

#ifdef QUAKE_OS30
	return;		/* os30/r30.c finds the lit surfaces itself */
#endif
	if (!r_dynamic.value)
		return;

	r_dlightframecount = r_framecount + 1;	// because the count hasn't
												//  advanced yet for this frame
	l = cl_dlights;

	for (i=0 ; i<MAX_DLIGHTS ; i++, l++)
	{
		if (l->die < cl.time || !l->radius)
			continue;
		R_MarkLights ( l, 1<<i, cl.worldmodel->nodes );
	}
}


/*
=============================================================================

LIGHT SAMPLING

=============================================================================
*/

/* The floor under a position never changes: remember the lightmap sample for
 * the last positions.  Models that stand still ask for the same one again. */
#define LIGHTSPOTS	64
typedef struct
{
	int			pos[3];			// bits of the position
	int			set;
	msurface_t	*surf;			// NULL = nothing below
	byte		*lightmap;		// NULL = surface without lightmap
} lightspot_t;
static lightspot_t	r_lightspots[LIGHTSPOTS];
static msurface_t	*r_lightsurf;	// result of RecursiveLightPoint
static byte			*r_lightsample;

void R_ClearLightSpots (void)
{
	memset (r_lightspots, 0, sizeof(r_lightspots));
}

static int R_SpotLight (msurface_t *surf, byte *lightmap)
{
	int			r = 0, maps;
	unsigned	scale;

	for (maps = 0 ; maps < MAXLIGHTMAPS && surf->styles[maps] != 255 ;
			maps++)
	{
		scale = d_lightstylevalue[surf->styles[maps]];
		r += *lightmap * scale;
		lightmap += ((surf->extents[0]>>4)+1) *
				((surf->extents[1]>>4)+1);
	}
	return r >> 8;
}

/* Finds the sample, returns -1 if there is no surface below */
int RecursiveLightPoint (mnode_t *node, vec3_t start, vec3_t end)
{
	int			r;
	float		front, back, frac;
	int			side;
	mplane_t	*plane;
	vec3_t		mid;
	msurface_t	*surf;
	int			s, t, ds, dt;
	int			i;
	mtexinfo_t	*tex;

	if (node->contents < 0)
		return -1;		// didn't hit anything
	
// calculate mid point

// FIXME: optimize for axial
	plane = node->plane;
	front = DotProduct (start, plane->normal) - plane->dist;
	back = DotProduct (end, plane->normal) - plane->dist;
	side = front < 0;
	
	if ( (back < 0) == side)
		return RecursiveLightPoint (node->children[side], start, end);
	
	frac = front / (front-back);
	mid[0] = start[0] + (end[0] - start[0])*frac;
	mid[1] = start[1] + (end[1] - start[1])*frac;
	mid[2] = start[2] + (end[2] - start[2])*frac;
	
// go down front side	
	r = RecursiveLightPoint (node->children[side], start, mid);
	if (r >= 0)
		return r;		// hit something
		
	if ( (back < 0) == side )
		return -1;		// didn't hit anuthing
		
// check for impact on this node

	surf = cl.worldmodel->surfaces + node->firstsurface;
	for (i=0 ; i<node->numsurfaces ; i++, surf++)
	{
		if (surf->flags & SURF_DRAWTILED)
			continue;	// no lightmaps

		tex = surf->texinfo;
		
		s = DotProduct (mid, tex->vecs[0]) + tex->vecs[0][3];
		t = DotProduct (mid, tex->vecs[1]) + tex->vecs[1][3];;

		if (s < surf->texturemins[0] ||
		t < surf->texturemins[1])
			continue;
		
		ds = s - surf->texturemins[0];
		dt = t - surf->texturemins[1];
		
		if ( ds > surf->extents[0] || dt > surf->extents[1] )
			continue;

		r_lightsurf = surf;
		r_lightsample = NULL;
		if (!surf->samples)
			return 0;

		ds >>= 4;
		dt >>= 4;

		r_lightsample = surf->samples + dt * ((surf->extents[0]>>4)+1) + ds;
		return 0;
	}

// go down back side
	return RecursiveLightPoint (node->children[!side], mid, end);
}

int R_LightPoint (vec3_t p)
{
	vec3_t		end;
	int			r, pos[3];
	lightspot_t	*spot;
	
	if (!cl.worldmodel->lightdata)
		return 255;

	memcpy (pos, p, sizeof(pos));
	r = pos[0] ^ (pos[1] >> 3) ^ pos[2];
	spot = &r_lightspots[(r ^ (r >> 9) ^ (r >> 16)) & (LIGHTSPOTS - 1)];
	if (!spot->set || spot->pos[0] != pos[0] || spot->pos[1] != pos[1]
		|| spot->pos[2] != pos[2])
	{
		end[0] = p[0];
		end[1] = p[1];
		end[2] = p[2] - 2048;

		r_lightsurf = NULL;
		r_lightsample = NULL;
		RecursiveLightPoint (cl.worldmodel->nodes, p, end);
		spot->pos[0] = pos[0];
		spot->pos[1] = pos[1];
		spot->pos[2] = pos[2];
		spot->set = 1;
		spot->surf = r_lightsurf;
		spot->lightmap = r_lightsample;
	}
	r = spot->lightmap ? R_SpotLight (spot->surf, spot->lightmap) : 0;

	if (r < r_refdef.ambientlight)
		r = r_refdef.ambientlight;

	return r;
}
