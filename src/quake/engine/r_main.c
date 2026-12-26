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
// r_main.c

#include "quakedef.h"
#include "r_local.h"
#include "d_local.h"
#include "of_emit.h"
#include "of_cache.h"
#include "sysreg_stub.h"

//define	PASSAGES

void		*colormap;
vec3_t		viewlightvec;
alight_t	r_viewlighting = {128, 192, viewlightvec};
int			r_numallocatededges;
qboolean	r_drawpolys;
qboolean	r_drawculledpolys;
qboolean	r_worldpolysbacktofront;
/* Distant alias models (trivial_accept == 3) render via recursive vertex
 * subdivision instead of the full gradient/edge-walk rasterizer — stock
 * WinQuake behaviour.  This was disabled while the subdiv path emitted one
 * GPU ring command per pixel; now that it does direct uncached FB stores
 * it skips ~300 cycles of per-triangle setup for tiny far-away triangles. */
qboolean	r_recursiveaffinetriangles = true;
int			r_pixbytes = 1;
float		r_aliasuvscale = 1.0f;
int			r_outofsurfaces;
int			r_outofedges;

qboolean	r_dowarp, r_dowarpold, r_viewchanged;

int			numbtofpolys;
btofpoly_t	*pbtofpolys;
mvertex_t	*r_pcurrentvertbase;

int			c_surf;
int			r_maxsurfsseen, r_maxedgesseen, r_cnumsurfs;
qboolean	r_surfsonstack;
int			r_clipflags;

byte		*r_warpbuffer;

byte		*r_stack_start;

qboolean	r_fov_greater_than_90;

//
// view origin
//
vec3_t	vup, base_vup;
vec3_t	vpn, base_vpn;
vec3_t	vright, base_vright;
vec3_t	r_origin;

//
// screen size info
//
refdef_t	r_refdef;
float		xcenter, ycenter;
float		xscale, yscale;
float		xscaleinv, yscaleinv;
float		xscaleshrink, yscaleshrink;
float		aliasxscale, aliasyscale, aliasxcenter, aliasycenter;

int		screenwidth;

float	pixelAspect;
float	screenAspect;
float	verticalFieldOfView;
float	xOrigin, yOrigin;

mplane_t	screenedge[4];

//
// refresh flags
//
int		r_framecount = 1;	// so frame counts initialized to 0 don't match
int		r_visframecount;
int		d_spanpixcount;
int		r_polycount;
int		r_drawnpolycount;
int		r_wholepolycount;

#define		VIEWMODNAME_LENGTH	256
char		viewmodname[VIEWMODNAME_LENGTH+1];
int			modcount;

int			*pfrustum_indexes[4];
int			r_frustum_indexes[4*6];

int		reinit_surfcache = 1;	// if 1, surface cache is currently empty and
								// must be reinitialized for current cache size

mleaf_t		*r_viewleaf, *r_oldviewleaf;

texture_t	*r_notexture_mip;


float		r_aliastransition, r_resfudge;

int		d_lightstylevalue[256];	// 8.8 fraction of base light value

void R_MarkLeaves (void);
static void R_ClearTopNodeMemo (void);

extern int pq_gpu_zwrite_pending;
extern cvar_t pq_gpu_world_light;
extern int D_PolysetHWTriangles (void);
/* Draw the models before the world, see d_local.h.  0 = after it. */
cvar_t	pq_models_first = {"pq_models_first", "1"};

cvar_t	r_draworder = {"r_draworder","0"};
cvar_t	r_clearcolor = {"r_clearcolor","2"};
cvar_t	r_fastsky = {"r_fastsky","0"};
cvar_t	r_flatwater = {"r_flatwater","0"};
cvar_t	r_waterwarp = {"r_waterwarp","0"};
cvar_t	r_fullbright = {"r_fullbright","0"};
cvar_t	r_dynamic = {"r_dynamic","0"};
cvar_t	r_drawentities = {"r_drawentities","1"};
cvar_t	r_drawviewmodel = {"r_drawviewmodel","1"};
cvar_t	r_drawparticles = {"r_drawparticles","0"};
cvar_t	r_hwspan = {"r_hwspan","1"};
cvar_t	r_hwzspan = {"r_hwzspan","1"};
cvar_t	r_hwspan_queue = {"r_hwspan_queue","1"};
cvar_t	r_gpuworld = {"r_gpuworld","1"};
cvar_t	r_drawflat = {"r_drawflat", "0"};
cvar_t	r_cullsize = {"r_cullsize", "2"};
cvar_t	r_ambient = {"r_ambient", "0"};
cvar_t	r_reportsurfout = {"r_reportsurfout", "0"};
cvar_t	r_maxsurfs = {"r_maxsurfs", "0"};
cvar_t	r_numsurfs = {"r_numsurfs", "0"};
cvar_t	r_reportedgeout = {"r_reportedgeout", "0"};
cvar_t	r_maxedges = {"r_maxedges", "0"};
cvar_t	r_numedges = {"r_numedges", "0"};
cvar_t	r_aliastransbase = {"r_aliastransbase", "200"};
cvar_t	r_aliastransadj = {"r_aliastransadj", "100"};
/* 1 = serve world textures (and their colormap) from the dedicated fast tier
 * (CRAM1) via the raw-miptex span path, exactly like the Doom port; 0 = main
 * memory.  Auto-falls back to main memory where there's no fast tier (MiSTer),
 * so the same build runs on both.  Override with "r_fasttex 0". */
cvar_t	r_fasttex = {"r_fasttex", "1"};
/* 1 = GPU triangle world path; 0 = CPU surface-cache span renderer.  Default 0:
 * the triangle edge-walker wedges the GPU on this bitstream (hangs at render
 * start even with textures in main memory), so the known-good span path runs by
 * default.  Set "r_worldtris 1" in config.cfg to retry the triangle path. */
cvar_t	r_worldtris = {"r_worldtris", "0"};

extern cvar_t	scr_fov;

void CreatePassages (void);
void SetVisibilityByPassages (void);

/*
==================
R_InitTextures
==================
*/
void	R_InitTextures (void)
{
	int		x,y, m;
	byte	*dest;
	
// create a simple checkerboard texture for the default
	r_notexture_mip = Hunk_AllocName (sizeof(texture_t) + 16*16+8*8+4*4+2*2, "notexture");
	
	r_notexture_mip->width = r_notexture_mip->height = 16;
	r_notexture_mip->offsets[0] = sizeof(texture_t);
	r_notexture_mip->offsets[1] = r_notexture_mip->offsets[0] + 16*16;
	r_notexture_mip->offsets[2] = r_notexture_mip->offsets[1] + 8*8;
	r_notexture_mip->offsets[3] = r_notexture_mip->offsets[2] + 4*4;
	
	for (m=0 ; m<4 ; m++)
	{
		dest = (byte *)r_notexture_mip + r_notexture_mip->offsets[m];
		for (y=0 ; y< (16>>m) ; y++)
			for (x=0 ; x< (16>>m) ; x++)
			{
				if (  (y< (8>>m) ) ^ (x< (8>>m) ) )
					*dest++ = 0;
				else
					*dest++ = 0xff;
			}
	}	
}

/*
===============
R_Fog_f

Accept and ignore "fog <density> <r> <g> <b>".  The re-release maps and
their QuakeC stuff this on level load (it is a GLQuake-era extension);
the software renderer has no fog, so the command exists purely to stop
'Unknown command "fog"' appearing on every load.  Silent by design --
the whole point is to remove console noise.
===============
*/
static void R_Fog_f (void)
{
}

/*
===============
R_Init
===============
*/
void R_Init (void)
{
	int		dummy;

// get stack position so we can guess if we are going to overflow
	r_stack_start = (byte *)&dummy;

	/* Microcode upload was for Quake's VLIW span rasterizer.  The
	 * openfpgaOS GPU has its pipeline baked into RTL, so nothing to do
	 * here — of_emit_init() (called from VID_Init) has already booted
	 * the GPU command ring. */

	R_InitTurb ();
	
	Cmd_AddCommand ("timerefresh", R_TimeRefresh_f);
	Cmd_AddCommand ("pointfile", R_ReadPointFile_f);
	Cmd_AddCommand ("fog", R_Fog_f);

	Cvar_RegisterVariable (&r_draworder);
	Cvar_RegisterVariable (&r_drawflat);
	Cvar_RegisterVariable (&r_cullsize);
	Cvar_RegisterVariable (&r_ambient);
	Cvar_RegisterVariable (&r_clearcolor);
	Cvar_RegisterVariable (&r_fastsky);
	Cvar_RegisterVariable (&r_flatwater);
	Cvar_RegisterVariable (&r_waterwarp);
	Cvar_RegisterVariable (&r_fullbright);
	Cvar_RegisterVariable (&r_dynamic);
	Cvar_RegisterVariable (&r_drawentities);
	Cvar_RegisterVariable (&r_drawviewmodel);
	Cvar_RegisterVariable (&r_drawparticles);
	Cvar_RegisterVariable (&pq_models_first);
	Cvar_RegisterVariable (&r_hwspan);
	Cvar_RegisterVariable (&r_hwzspan);
	Cvar_RegisterVariable (&r_hwspan_queue);
	Cvar_RegisterVariable (&r_gpuworld);
	Cvar_RegisterVariable (&r_reportsurfout);
	Cvar_RegisterVariable (&r_maxsurfs);
	Cvar_RegisterVariable (&r_numsurfs);
	Cvar_RegisterVariable (&r_reportedgeout);
	Cvar_RegisterVariable (&r_maxedges);
	Cvar_RegisterVariable (&r_numedges);
	Cvar_RegisterVariable (&r_aliastransbase);
	Cvar_RegisterVariable (&r_aliastransadj);
	Cvar_RegisterVariable (&r_fasttex);
	Cvar_RegisterVariable (&r_worldtris);

	Cvar_SetValue ("r_maxedges", (float)NUMSTACKEDGES);
	Cvar_SetValue ("r_maxsurfs", (float)NUMSTACKSURFACES);

	view_clipplanes[0].leftedge = true;
	view_clipplanes[1].rightedge = true;
	view_clipplanes[1].leftedge = view_clipplanes[2].leftedge =
			view_clipplanes[3].leftedge = false;
	view_clipplanes[0].rightedge = view_clipplanes[2].rightedge =
			view_clipplanes[3].rightedge = false;

	r_refdef.xOrigin = XCENTERING;
	r_refdef.yOrigin = YCENTERING;

	R_InitParticles ();

// TODO: collect 386-specific code in one place
#if	id386
	Sys_MakeCodeWriteable ((long)R_EdgeCodeStart,
					     (long)R_EdgeCodeEnd - (long)R_EdgeCodeStart);
#endif	// id386

	D_Init ();
}

/*
===============
R_CreateWorldTextures

Hand every world miptex (all four mip levels, uploaded contiguously) to the
texture manager, which places each in the best memory for the target and returns
an opaque GPU base address.  Per-mip tex_addr is gpu_tex_addr + (offsets[mip] −
offsets[0]), which stays inside the uploaded block.  Called once per map from
R_NewMap after the BSP (and its textures) load.
===============
*/
static unsigned R_MipBlockBytes (const texture_t *tx)
{
	/* mip0 + mip1 + mip2 + mip3 stored contiguously after the struct:
	 * w*h*(1 + 1/4 + 1/16 + 1/64) = w*h*85/64.  Matches Mod_LoadTextures. */
	return (tx->width * tx->height / 64) * 85;
}

int		r_world_tris;	// set from HW caps below

void R_CreateWorldTextures (void)
{
	model_t		*m;
	int			i, pass;

	/* New level: reset the manager (clears placement, re-applies the colormap,
	 * latches of_emit_fasttex_active from r_fasttex), then re-create textures. */
	of_emit_tex_reset ();

	/* Select the world draw path: opt-in (r_worldtris) AND the runtime GPU caps
	 * must advertise the HW triangle edge walker + param-span z-test.  Default
	 * off, so a bitstream without the path (or with an unproven one) renders via
	 * the span renderer instead of being forced onto a broken path.  Fast
	 * textures (CRAM1) ride the span path independently. */
	{
		int tri_cap  = of_emit_gpu_ready () && of_emit_supports (OF_EMIT_CAP_TRIANGLES);
		int z_cap    = of_emit_supports (OF_EMIT_CAP_PARAM_SPAN_ZTEST);
		r_world_tris = (r_worldtris.value != 0) && tri_cap && z_cap;
		Con_Printf ("world path: tri_cap=%d ztest_cap=%d fastmem=%d r_worldtris=%g "
		            "r_fasttex=%g -> %s, fasttex=%s\n",
		            tri_cap, z_cap, of_emit_has_fast_mem (),
		            r_worldtris.value, r_fasttex.value,
		            r_world_tris ? "GPU triangles" : "CPU spans",
		            of_emit_fasttex_active () ? "CRAM1" : "main mem");
	}

	m = cl.worldmodel;
	if (!m || !m->textures || m->numtextures <= 0)
		return;

	/* Second pass only when a texture did not fit the fast tier: the whole
	 * map then falls back to main memory, since the fetch route is shared. */
	for (pass = 0; pass < 2; pass++)
	{
		for (i = 0; i < m->numtextures; i++)
		{
			texture_t *tx = m->textures[i];
			if (!tx)
				continue;
			tx->gpu_tex_addr = of_emit_tex_create(
				(byte *)tx + tx->offsets[0],
				(uint16_t)tx->width, (uint16_t)tx->height, R_MipBlockBytes(tx));
		}
		r_notexture_mip->gpu_tex_addr = of_emit_tex_create(
			(byte *)r_notexture_mip + r_notexture_mip->offsets[0],
			(uint16_t)r_notexture_mip->width, (uint16_t)r_notexture_mip->height,
			R_MipBlockBytes(r_notexture_mip));
		if (!of_emit_fasttex_active () || of_emit_fasttex_spill_count () == 0)
			break;
		Con_Printf ("fastmem: %d world tex did not fit, using main memory for this map\n",
		            of_emit_fasttex_spill_count ());
		of_emit_tex_fallback_main ();
	}

	if (of_emit_fasttex_active ())
		Con_Printf ("fastmem: %u KB total, %u KB free, %d world tex spilled to SDRAM\n",
		            of_emit_fasttex_size () >> 10, of_emit_fasttex_budget_free () >> 10,
		            of_emit_fasttex_spill_count ());
}

/*
===============
R_NewMap
===============
*/
extern void R_BspCache_Init(void);

void R_NewMap (void)
{
	extern void	R_ClearLightSpots (void);
	int		i;

	R_ClearTopNodeMemo ();

// clear out efrags in case the level hasn't been reloaded
// FIXME: is this one short?
	for (i=0 ; i<cl.worldmodel->numleafs ; i++)
		cl.worldmodel->leafs[i].efrags = NULL;

	/* Allocate and seed the SoA vis/flags arrays that r_bsp.c uses
	 * during R_RecursiveWorldNode. Must happen after worldmodel is
	 * loaded, but before R_RenderWorld runs — R_NewMap is the
	 * canonical hook. */
	R_BspCache_Init();

	/* Hand the world's textures to the texture manager for this level (it picks
	 * the memory; the same call works on every target). */
	R_CreateWorldTextures ();

	r_viewleaf = NULL;
	R_ClearParticles ();

	r_cnumsurfs = r_maxsurfs.value;

	if (r_cnumsurfs <= MINSURFACES)
		r_cnumsurfs = MINSURFACES;

	if (r_cnumsurfs > NUMSTACKSURFACES)
	{
		surfaces = Hunk_AllocName (r_cnumsurfs * sizeof(surf_t), "surfaces");
		surface_p = surfaces;
		surf_max = &surfaces[r_cnumsurfs];
		r_surfsonstack = false;
	// surface 0 doesn't really exist; it's just a dummy because index 0
	// is used to indicate no edge attached to surface
		surfaces--;
		R_SurfacePatch ();
	}
	else
	{
		r_surfsonstack = true;
	}

	r_maxedgesseen = 0;
	r_maxsurfsseen = 0;

	r_numallocatededges = r_maxedges.value;

	if (r_numallocatededges < MINEDGES)
		r_numallocatededges = MINEDGES;

	if (r_numallocatededges <= NUMSTACKEDGES)
	{
		auxedges = NULL;
	}
	else
	{
		auxedges = Hunk_AllocName (r_numallocatededges * sizeof(edge_t),
								   "edges");
	}

	r_dowarpold = false;
	r_viewchanged = false;
#ifdef PASSAGES
CreatePassages ();
#endif
}


/*
===============
R_SetVrect
===============
*/
void R_SetVrect (vrect_t *pvrectin, vrect_t *pvrect, int lineadj)
{
	int		h;
	float	size;

	size = scr_viewsize.value > 100 ? 100 : scr_viewsize.value;
	if (cl.intermission)
	{
		size = 100;
		lineadj = 0;
	}
	size /= 100;

	h = pvrectin->height - lineadj;
	pvrect->width = pvrectin->width * size;
	if (pvrect->width < 96)
	{
		size = 96.0 / pvrectin->width;
		pvrect->width = 96;	// min for icons
	}
	pvrect->width &= ~7;
	pvrect->height = pvrectin->height * size;
	if (pvrect->height > pvrectin->height - lineadj)
		pvrect->height = pvrectin->height - lineadj;

	pvrect->height &= ~1;

	pvrect->x = (pvrectin->width - pvrect->width)/2;
	pvrect->y = (h - pvrect->height)/2;

	{
		if (lcd_x.value)
		{
			pvrect->y >>= 1;
			pvrect->height >>= 1;
		}
	}
}


/*
===============
R_ViewChanged

Called every time the vid structure or r_refdef changes.
Guaranteed to be called before the first refresh
===============
*/
void R_ViewChanged (vrect_t *pvrect, int lineadj, float aspect)
{
	int		i;
	float	res_scale;

	r_viewchanged = true;

	R_SetVrect (pvrect, &r_refdef.vrect, lineadj);

	r_refdef.horizontalFieldOfView = 2.0f * tanf (r_refdef.fov_x/360*M_PI);
	r_refdef.fvrectx = (float)r_refdef.vrect.x;
	r_refdef.fvrectx_adj = (float)r_refdef.vrect.x - 0.5;
	r_refdef.vrect_x_adj_shift20 = (r_refdef.vrect.x<<20) + (1<<19) - 1;
	r_refdef.fvrecty = (float)r_refdef.vrect.y;
	r_refdef.fvrecty_adj = (float)r_refdef.vrect.y - 0.5;
	r_refdef.vrectright = r_refdef.vrect.x + r_refdef.vrect.width;
	r_refdef.vrectright_adj_shift20 = (r_refdef.vrectright<<20) + (1<<19) - 1;
	r_refdef.fvrectright = (float)r_refdef.vrectright;
	r_refdef.fvrectright_adj = (float)r_refdef.vrectright - 0.5;
	r_refdef.vrectrightedge = (float)r_refdef.vrectright - 0.99;
	r_refdef.vrectbottom = r_refdef.vrect.y + r_refdef.vrect.height;
	r_refdef.fvrectbottom = (float)r_refdef.vrectbottom;
	r_refdef.fvrectbottom_adj = (float)r_refdef.vrectbottom - 0.5;

	r_refdef.aliasvrect.x = (int)(r_refdef.vrect.x * r_aliasuvscale);
	r_refdef.aliasvrect.y = (int)(r_refdef.vrect.y * r_aliasuvscale);
	r_refdef.aliasvrect.width = (int)(r_refdef.vrect.width * r_aliasuvscale);
	r_refdef.aliasvrect.height = (int)(r_refdef.vrect.height * r_aliasuvscale);
	r_refdef.aliasvrectright = r_refdef.aliasvrect.x +
			r_refdef.aliasvrect.width;
	r_refdef.aliasvrectbottom = r_refdef.aliasvrect.y +
			r_refdef.aliasvrect.height;

	pixelAspect = aspect;
	xOrigin = r_refdef.xOrigin;
	yOrigin = r_refdef.yOrigin;
	
	screenAspect = r_refdef.vrect.width*pixelAspect /
			r_refdef.vrect.height;
// 320*200 1.0 pixelAspect = 1.6 screenAspect
// 320*240 1.0 pixelAspect = 1.3333 screenAspect
// proper 320*200 pixelAspect = 0.8333333

	verticalFieldOfView = r_refdef.horizontalFieldOfView / screenAspect;

// values for perspective projection
// if math were exact, the values would range from 0.5 to to range+0.5
// hopefully they wll be in the 0.000001 to range+.999999 and truncate
// the polygon rasterization will never render in the first row or column
// but will definately render in the [range] row and column, so adjust the
// buffer origin to get an exact edge to edge fill
	xcenter = ((float)r_refdef.vrect.width * (float)XCENTERING) +
			r_refdef.vrect.x - 0.5f;
	aliasxcenter = xcenter * r_aliasuvscale;
	ycenter = ((float)r_refdef.vrect.height * (float)YCENTERING) +
			r_refdef.vrect.y - 0.5f;
	aliasycenter = ycenter * r_aliasuvscale;

	xscale = r_refdef.vrect.width / r_refdef.horizontalFieldOfView;
	aliasxscale = xscale * r_aliasuvscale;
	xscaleinv = 1.0f / xscale;
	yscale = xscale * pixelAspect;
	aliasyscale = yscale * r_aliasuvscale;
	yscaleinv = 1.0f / yscale;
	xscaleshrink = (r_refdef.vrect.width-6)/r_refdef.horizontalFieldOfView;
	yscaleshrink = xscaleshrink*pixelAspect;

// left side clip
	screenedge[0].normal[0] = -1.0f / (xOrigin*r_refdef.horizontalFieldOfView);
	screenedge[0].normal[1] = 0;
	screenedge[0].normal[2] = 1;
	screenedge[0].type = PLANE_ANYZ;
	
// right side clip
	screenedge[1].normal[0] =
			1.0f / ((1.0f-xOrigin)*r_refdef.horizontalFieldOfView);
	screenedge[1].normal[1] = 0;
	screenedge[1].normal[2] = 1;
	screenedge[1].type = PLANE_ANYZ;
	
// top side clip
	screenedge[2].normal[0] = 0;
	screenedge[2].normal[1] = -1.0f / (yOrigin*verticalFieldOfView);
	screenedge[2].normal[2] = 1;
	screenedge[2].type = PLANE_ANYZ;
	
// bottom side clip
	screenedge[3].normal[0] = 0;
	screenedge[3].normal[1] = 1.0f / ((1.0f-yOrigin)*verticalFieldOfView);
	screenedge[3].normal[2] = 1;	
	screenedge[3].type = PLANE_ANYZ;
	
	for (i=0 ; i<4 ; i++)
		VectorNormalize (screenedge[i].normal);

	res_scale = sqrtf((float)(r_refdef.vrect.width * r_refdef.vrect.height) /
			          (320.0f * 152.0f)) *
			(2.0f / r_refdef.horizontalFieldOfView);
	r_aliastransition = r_aliastransbase.value * res_scale;
	r_resfudge = r_aliastransadj.value * res_scale;

	if (scr_fov.value <= 90.0)
		r_fov_greater_than_90 = false;
	else
		r_fov_greater_than_90 = true;

// TODO: collect 386-specific code in one place
#if	id386
	if (r_pixbytes == 1)
	{
		Sys_MakeCodeWriteable ((long)R_Surf8Start,
						     (long)R_Surf8End - (long)R_Surf8Start);
		colormap = vid.colormap;
		R_Surf8Patch ();
	}
	else
	{
		Sys_MakeCodeWriteable ((long)R_Surf16Start,
						     (long)R_Surf16End - (long)R_Surf16Start);
		colormap = vid.colormap16;
		R_Surf16Patch ();
	}
#endif	// id386

	D_ViewChanged ();
}


/*
===============
R_MarkLeaf
===============
*/
static void R_MarkLeaf (mleaf_t *leaf)
{
	mnode_t	*node;

	node = (mnode_t *)leaf;
	do
	{
		if (node->visframe == r_visframecount)
			break;
		node->visframe = r_visframecount;
		node = node->parent;
	} while (node);
}

/*
===============
R_MarkLeaves

Reads the view leaf's compressed PVS row directly (as Mod_DecompressVis
would expand it), skipping zero runs
===============
*/
void R_MarkLeaves (void)
{
	byte	*in;
	mleaf_t	*leafs, *leaf;
	int		i, b, row, numleafs;

	if (r_oldviewleaf == r_viewleaf)
		return;
	
	r_visframecount++;
	r_oldviewleaf = r_viewleaf;

	numleafs = cl.worldmodel->numleafs;
	leafs = cl.worldmodel->leafs + 1;

	if (r_viewleaf == cl.worldmodel->leafs || !r_viewleaf->compressed_vis)
	{	// no vis info, so everything is visible
		for (i=0 ; i<numleafs ; i++)
			R_MarkLeaf (leafs + i);
		return;
	}

	row = (numleafs+7)>>3;
	in = r_viewleaf->compressed_vis;
	i = 0;
	while (i < row)
	{
		b = *in++;
		if (!b)
		{
			i += *in++;
			continue;
		}

		leaf = leafs + (i<<3);
		if (++i == row && (numleafs & 7))
			b &= (1<<(numleafs & 7)) - 1;

		for ( ; b ; b >>= 1, leaf++)
			if (b & 1)
				R_MarkLeaf (leaf);
	}
}


/*
=============
R_DrawEntitiesOnList
=============
*/
PQ_HOT void R_DrawEntitiesOnList (void)
{
	int			i, j;
	int			lnum;
	alight_t	lighting;
// FIXME: remove and do real lighting
	float		lightvec[3] = {-1, 0, 0};
	vec3_t		dist;
	float		add;

	if (!r_drawentities.value)
		return;

	for (i=0 ; i<cl_numvisedicts ; i++)
	{
		currententity = cl_visedicts[i];

		if (currententity == &cl_entities[cl.viewentity])
			continue;	// don't draw the player

		switch (currententity->model->type)
		{
		case mod_sprite:
			VectorCopy (currententity->origin, r_entorigin);
			VectorSubtract (r_origin, r_entorigin, modelorg);
			R_DrawSprite ();
			break;

		case mod_alias:
			VectorCopy (currententity->origin, r_entorigin);
			VectorSubtract (r_origin, r_entorigin, modelorg);

		// see if the bounding box lets us trivially reject, also sets
		// trivial accept status
			if (R_AliasCheckBBox ())
			{
				j = R_LightPoint (currententity->origin);
	
				lighting.ambientlight = j;
				lighting.shadelight = j;

				lighting.plightvec = lightvec;

				if (r_dynamic.value)
				{
					for (lnum=0 ; lnum<MAX_DLIGHTS ; lnum++)
					{
						if (cl_dlights[lnum].die >= cl.time)
						{
							VectorSubtract (currententity->origin,
											cl_dlights[lnum].origin,
											dist);
							float dist_sq = DotProduct(dist, dist);
							float rad = cl_dlights[lnum].radius;
							if (dist_sq < rad * rad) {
								add = rad - __builtin_sqrtf(dist_sq);
								if (add > 0)
									lighting.ambientlight += add;
							}
						}
					}
				}
	
			// clamp lighting so it doesn't overbright as much
				if (lighting.ambientlight > 128)
					lighting.ambientlight = 128;
				if (lighting.ambientlight + lighting.shadelight > 192)
					lighting.shadelight = 192 - lighting.ambientlight;

				R_AliasDrawModel (&lighting);
				if (d_mf_draw)
					D_ModelsCommit ();
			}

			break;

		default:
			break;
		}
	}
}

/*
=============
R_DrawViewModel
=============
*/
void R_DrawViewModel (void)
{
// FIXME: remove and do real lighting
	float		lightvec[3] = {-1, 0, 0};
	int			j;
	int			lnum;
	vec3_t		dist;
	float		add;
	dlight_t	*dl;
	
	if (!r_drawviewmodel.value || r_fov_greater_than_90)
		return;

	if (cl.items & IT_INVISIBILITY)
		return;

	if (cl.stats[STAT_HEALTH] <= 0)
		return;

	currententity = &cl.viewent;
	if (!currententity->model)
		return;

	VectorCopy (currententity->origin, r_entorigin);
	VectorSubtract (r_origin, r_entorigin, modelorg);

	VectorCopy (vup, viewlightvec);
	VectorInverse (viewlightvec);

	j = R_LightPoint (currententity->origin);

	if (j < 24)
		j = 24;		// allways give some light on gun
	r_viewlighting.ambientlight = j;
	r_viewlighting.shadelight = j;

// add dynamic lights
	if (r_dynamic.value)
	{
		for (lnum=0 ; lnum<MAX_DLIGHTS ; lnum++)
		{
			dl = &cl_dlights[lnum];
			if (!dl->radius)
				continue;
			if (dl->die < cl.time)
				continue;

			VectorSubtract (currententity->origin, dl->origin, dist);
			float dist_sq = DotProduct(dist, dist);
			float rad = dl->radius;
			if (dist_sq < rad * rad) {
				add = rad - __builtin_sqrtf(dist_sq);
				if (add > 0)
					r_viewlighting.ambientlight += add;
			}
		}
	}

// clamp lighting so it doesn't overbright as much
	if (r_viewlighting.ambientlight > 128)
		r_viewlighting.ambientlight = 128;
	if (r_viewlighting.ambientlight + r_viewlighting.shadelight > 192)
		r_viewlighting.shadelight = 192 - r_viewlighting.ambientlight;

	r_viewlighting.plightvec = lightvec;

#ifdef QUAKE2
	cl.light_level = r_viewlighting.ambientlight;
#endif

	R_AliasDrawModel (&r_viewlighting);
}


/*
=============
R_BmodelCheckBBox
=============
*/
int R_BmodelCheckBBox (model_t *clmodel, float *minmaxs)
{
	int			i, *pindex, clipflags;
	vec3_t		acceptpt, rejectpt;
	float		d;

	clipflags = 0;

	if (currententity->angles[0] || currententity->angles[1]
		|| currententity->angles[2])
	{
		for (i=0 ; i<4 ; i++)
		{
			d = DotProduct (currententity->origin, view_clipplanes[i].normal);
			d -= view_clipplanes[i].dist;

			if (d <= -clmodel->radius)
				return BMODEL_FULLY_CLIPPED;

			if (d <= clmodel->radius)
				clipflags |= (1<<i);
		}
	}
	else
	{
		for (i=0 ; i<4 ; i++)
		{
		// generate accept and reject points
		// FIXME: do with fast look-ups or integer tests based on the sign bit
		// of the floating point values

			pindex = pfrustum_indexes[i];

			rejectpt[0] = minmaxs[pindex[0]];
			rejectpt[1] = minmaxs[pindex[1]];
			rejectpt[2] = minmaxs[pindex[2]];
			
			d = DotProduct (rejectpt, view_clipplanes[i].normal);
			d -= view_clipplanes[i].dist;

			if (d <= 0)
				return BMODEL_FULLY_CLIPPED;

			acceptpt[0] = minmaxs[pindex[3+0]];
			acceptpt[1] = minmaxs[pindex[3+1]];
			acceptpt[2] = minmaxs[pindex[3+2]];

			d = DotProduct (acceptpt, view_clipplanes[i].normal);
			d -= view_clipplanes[i].dist;

			if (d <= 0)
				clipflags |= (1<<i);
		}
	}

	return clipflags;
}


/*
=============
R_TopNodeMemo

R_SplitEntityOnNode2 walks the world tree from the root for every visible
brush model, and its answer is a pure function of the entity's box and the
PVS generation (r_visframecount, which only changes when the view leaf
changes).  Most brush models stand still, so cache the last answer per
entity; R_NewMap clears the table.
=============
*/
typedef struct
{
	entity_t	*ent;
	int			visframe;
	float		box[6];
	mnode_t		*topnode;
	int			pad[7];		/* one 64-byte cache line per entry */
} topnodememo_t;

#define TOPNODE_MEMO_BITS	6
static topnodememo_t	r_topnode_memo[1<<TOPNODE_MEMO_BITS]
	__attribute__((aligned(64)));

static void R_ClearTopNodeMemo (void)
{
	memset (r_topnode_memo, 0, sizeof(r_topnode_memo));
}

static __attribute__((noinline)) mnode_t *R_BmodelTopNode (float *minmaxs)
{
	topnodememo_t	*memo;
	unsigned		slot;
	int				j;

	/* hash the entity's slot number, not its address, so the table's hit
	 * rate does not depend on where the linker put cl_entities */
	slot = (unsigned)(((uintptr_t)currententity - (uintptr_t)cl_entities)
		/ sizeof(entity_t));
	memo = &r_topnode_memo[(slot * 2654435761u) >> (32 - TOPNODE_MEMO_BITS)];

	if (memo->ent == currententity &&
		memo->visframe == r_visframecount &&
		memo->box[0] == minmaxs[0] && memo->box[1] == minmaxs[1] &&
		memo->box[2] == minmaxs[2] && memo->box[3] == minmaxs[3] &&
		memo->box[4] == minmaxs[4] && memo->box[5] == minmaxs[5])
		return memo->topnode;

	r_pefragtopnode = NULL;

	for (j=0 ; j<3 ; j++)
	{
		r_emins[j] = minmaxs[j];
		r_emaxs[j] = minmaxs[3+j];
		memo->box[j] = minmaxs[j];
		memo->box[3+j] = minmaxs[3+j];
	}

	R_SplitEntityOnNode2 (cl.worldmodel->nodes);

	memo->ent = currententity;
	memo->visframe = r_visframecount;
	memo->topnode = r_pefragtopnode;

	return r_pefragtopnode;
}

/*
=============
R_DrawBEntitiesOnList
=============
*/
void R_DrawBEntitiesOnList (void)
{
	int			i, j, k, clipflags;
	vec3_t		oldorigin;
	model_t		*clmodel;
	float		minmaxs[6];

	if (!r_drawentities.value)
		return;

	VectorCopy (modelorg, oldorigin);
	insubmodel = true;
	r_dlightframecount = r_framecount;

	for (i=0 ; i<cl_numvisedicts ; i++)
	{
		currententity = cl_visedicts[i];

		switch (currententity->model->type)
		{
		case mod_brush:

			clmodel = currententity->model;

		// see if the bounding box lets us trivially reject, also sets
		// trivial accept status
			for (j=0 ; j<3 ; j++)
			{
				minmaxs[j] = currententity->origin[j] +
						clmodel->mins[j];
				minmaxs[3+j] = currententity->origin[j] +
						clmodel->maxs[j];
			}

			clipflags = R_BmodelCheckBBox (clmodel, minmaxs);

			if (clipflags != BMODEL_FULLY_CLIPPED)
			{
				VectorCopy (currententity->origin, r_entorigin);
				VectorSubtract (r_origin, r_entorigin, modelorg);
			// FIXME: is this needed?
				VectorCopy (modelorg, r_worldmodelorg);
		
				r_pcurrentvertbase = clmodel->vertexes;
		
			// FIXME: stop transforming twice
				R_RotateBmodel ();

			// calculate dynamic lighting for bmodel if it's not an
			// instanced model
				if (r_dynamic.value && clmodel->firstmodelsurface != 0)
				{
					for (k=0 ; k<MAX_DLIGHTS ; k++)
					{
						if ((cl_dlights[k].die < cl.time) ||
							(!cl_dlights[k].radius))
						{
							continue;
						}

						R_MarkLights (&cl_dlights[k], 1<<k,
							clmodel->nodes + clmodel->hulls[0].firstclipnode);
					}
				}

			// if the driver wants polygons, deliver those. Z-buffering is on
			// at this point, so no clipping to the world tree is needed, just
			// frustum clipping
				if (r_drawpolys | r_drawculledpolys)
				{
					R_ZDrawSubmodelPolys (clmodel);
				}
				else
				{
					r_pefragtopnode = R_BmodelTopNode (minmaxs);

					if (r_pefragtopnode)
					{
						currententity->topnode = r_pefragtopnode;
	
						if (r_pefragtopnode->contents >= 0)
						{
						// not a leaf; has to be clipped to the world BSP
							r_clipflags = clipflags;
							R_DrawSolidClippedSubmodelPolygons (clmodel);
						}
						else
						{
						// falls entirely in one leaf, so we just put all the
						// edges in the edge list and let 1/z sorting handle
						// drawing order
							R_DrawSubmodelPolygons (clmodel, clipflags);
						}
	
						currententity->topnode = NULL;
					}
				}

			// put back world rotation and frustum clipping		
			// FIXME: R_RotateBmodel should just work off base_vxx
				VectorCopy (base_vpn, vpn);
				VectorCopy (base_vup, vup);
				VectorCopy (base_vright, vright);
				VectorCopy (oldorigin, modelorg);
				R_TransformFrustum ();
			}

			break;

		default:
			break;
		}
	}

	insubmodel = false;
}


/*
================
R_ModelsFirst

Can the CPU draw this view's models before the GPU draws the world?  Not if
the GPU draws the models, or if something else needs the depth of the world:
sprites and live particles.
================
*/
static int R_ModelsFirst (void)
{
	extern struct particle_s	*active_particles;
	int							i;

	if (!pq_models_first.value || !D_ModelsFirstOk () ||
		D_PolysetHWTriangles () || r_world_tris || of_emit_fasttex_active () ||
		(int)pq_gpu_world_light.value == 1 || r_drawflat.value ||
		r_drawpolys || r_drawculledpolys)
		return 0;
	if (r_drawparticles.value && active_particles)
		return 0;
	if (r_drawentities.value)
		for (i=0 ; i<cl_numvisedicts ; i++)
			if (cl_visedicts[i]->model->type == mod_sprite)
				return 0;
	return 1;
}

static void R_DrawModelsFirst (void)
{
	vec3_t		oldorigin;
	entity_t	*oldentity = currententity;

	VectorCopy (modelorg, oldorigin);
	D_ModelsBegin ();
	R_DrawEntitiesOnList ();
	D_ModelsEnd ();
	VectorCopy (oldorigin, modelorg);
	currententity = oldentity;
}

/*
================
R_EdgeDrawing
================
*/
/* Keep edge/surface scratch off the tiny BRAM stack.
 * On RV32 this function can otherwise allocate >100KB stack frame. */
static edge_t pq_ledge_scratch[NUMSTACKEDGES +
                               ((CACHE_SIZE - 1) / sizeof(edge_t)) + 1];
static surf_t pq_lsurf_scratch[NUMSTACKSURFACES +
                               ((CACHE_SIZE - 1) / sizeof(surf_t)) + 1];

/* world-render sub-phase timings (seconds), filled when host_speeds is set
 * and read by the host.c per-second trace (the single render trace). */
float r_t_setup = 0, r_t_edges = 0, r_t_alias = 0, r_t_view = 0, r_t_part = 0, r_t_warp = 0;
float r_t_rworld = 0, r_t_bent = 0, r_t_scan = 0, r_t_surf = 0;  /* surf += from r_edge.c */
/* [surf] sub-split.  Only the rare paths are bracketed (cache rebuilds,
 * CPU z-fills, sky, water) so the per-surface cache-hit path stays free
 * of timer ecalls; host.c derives emit = surf - cache - z - sky - turb. */
float r_t_surfcache = 0;	/* D_CacheSurface miss path += from d_surf.c */
float r_t_surfz = 0;		/* D_DrawZSpans += from d_edge.c */
float r_t_surfsky = 0;		/* D_DrawSkyScans8 += from d_edge.c */
float r_t_surfturb = 0;		/* Turbulent8 += from d_edge.c */
int r_c_surfmiss = 0;		/* surface-cache rebuilds this frame */
static float r_t_models = 0;	/* models drawn before the world, in 'edges' */
static float r_prof_t0;   /* R_RenderView_ phase timer */
static float r_prof_t1;   /* R_EdgeDrawing phase timer (nested under 'edges') */
extern cvar_t host_speeds;
#define R_PROF (host_speeds.value != 0)

PQ_HOT void R_EdgeDrawing (void)
{
	if (R_PROF) {
		/* D_DrawSurfaces and its callees accumulate into these */
		r_t_surf = 0;
		r_t_surfcache = 0;
		r_t_surfz = 0;
		r_t_surfsky = 0;
		r_t_surfturb = 0;
		r_c_surfmiss = 0;
	}

	if (auxedges)
	{
		r_edges = auxedges;
	}
	else
	{
		r_edges =  (edge_t *)
				(((long)&pq_ledge_scratch[0] + CACHE_SIZE - 1) & ~(CACHE_SIZE - 1));
	}

	if (r_surfsonstack)
	{
		surfaces =  (surf_t *)
				(((long)&pq_lsurf_scratch[0] + CACHE_SIZE - 1) & ~(CACHE_SIZE - 1));
		surf_max = &surfaces[r_cnumsurfs];
	// surface 0 doesn't really exist; it's just a dummy because index 0
	// is used to indicate no edge attached to surface
		surfaces--;
		R_SurfacePatch ();
	}

	R_BeginEdgeFrame ();

	extern int r_gpu_world_direct_active;
#if D_GPU_WORLD_DIRECT
	r_gpu_world_direct_active = ((int)r_gpuworld.value != 0) &&
		of_emit_supports(OF_EMIT_CAP_TRIANGLES);
	if (r_gpu_world_direct_active)
		VID_SyncFrame (), of_emit_clear(OF_EMIT_CLEAR_COLOR,
		              (uint16_t)((int)r_clearcolor.value & 0xFF), 0);
#else
	r_gpu_world_direct_active = 0;
#endif

	if (R_PROF) r_prof_t1 = Sys_FloatTime ();
	R_RenderWorld ();
	if (R_PROF) r_t_rworld = Sys_FloatTime () - r_prof_t1;
	SNDDMA_FillRing();

	if (r_drawculledpolys)
		R_ScanEdges ();

// only the world can be drawn back to front with no z reads or compares, just
// z writes, so have the driver turn z compares on now
	D_TurnZOn ();

	/* Bmodels share the same OF_EMIT_PERSP+DEPTH_WRITE span path as
	 * world surfaces, so there's no GPU state ordering that requires
	 * a drain between them. Per-surface kicks in D_DrawSpans8 keep
	 * the GPU consuming concurrently. The two of_emit_finish() drains
	 * that used to bracket this call were removed: previously they
	 * forced a full pipeline drain twice per frame "for insurance"
	 * but blocked CPU on GPU each time. */
	if (R_PROF) r_prof_t1 = Sys_FloatTime ();
	R_DrawBEntitiesOnList ();
	if (R_PROF) r_t_bent = Sys_FloatTime () - r_prof_t1;
	SNDDMA_FillRing();

	/* The BSP walk has added the static models to the list by now. */
	d_mf_on = R_ModelsFirst ();
	if (d_mf_on)
	{
		if (R_PROF) r_prof_t1 = Sys_FloatTime ();
		R_DrawModelsFirst ();
		r_t_models = R_PROF ? Sys_FloatTime () - r_prof_t1 : 0;
		SNDDMA_FillRing();
	}

	if (R_PROF) r_prof_t1 = Sys_FloatTime ();
	if (!(r_drawpolys | r_drawculledpolys))
		R_ScanEdges ();
	if (R_PROF) r_t_scan = Sys_FloatTime () - r_prof_t1;
}


/*
================
R_RenderView

r_refdef must be set before the first call
================
*/
void R_RenderView_ (void)
{
	/* d_scan.c owns the storage; rasterizing into it goes through the
	 * uncached alias, like the real framebuffer, so GPU writes and CPU
	 * writes cannot collide in a D-cache line. */
	r_warpbuffer = (byte *)of_uncached (d_warpbuffer);


	if (R_PROF) r_prof_t0 = Sys_FloatTime ();
	R_SetupFrame ();

#ifdef PASSAGES
SetVisibilityByPassages ();
#else
	R_MarkLeaves ();	// done here so we know if we're in water
#endif
	if (R_PROF) r_t_setup = Sys_FloatTime () - r_prof_t0;

// make FDIV fast. This reduces timing precision after we've been running for a
// while, so we don't do it globally.  This also sets chop mode, and we do it
// here so that setup stuff like the refresh area calculations match what's
// done in screen.c
	/* No FPU mode switch needed on this target. */

	if (!cl_entities[0].model || !cl.worldmodel)
		Sys_Error ("R_RenderView: NULL worldmodel");


	/* Z clear is queued on the GPU at the end of each frame before the
	 * flip fence. First frame has no previous clear, so do one now. */
	{
		static qboolean zclear_started = false;
		if (!zclear_started) {
			VID_SyncFrame ();
			of_emit_clear(OF_EMIT_CLEAR_DEPTH, 0, 0);
			of_emit_finish();
			zclear_started = true;
		}
	}

	pq_gpu_zwrite_pending = 0;
	if (R_PROF) r_prof_t0 = Sys_FloatTime ();
	R_EdgeDrawing ();
	if (R_PROF) r_t_edges = Sys_FloatTime () - r_prof_t0;

	// Top up audio FIFO mid-frame to prevent underrun during long renders.
	// Only touches DMA buffer (~16KB) + FIFO MMIO — minimal D-cache impact.
	S_ExtraUpdate();


	/* No global drain before entities: every CPU consumer inside this
	 * phase self-drains on pq_gpu_zwrite_pending (D_PolysetDrawSpans8,
	 * D_PolysetDrawFinalVerts, D_DrawSubdiv, the sprite CPU fallback in
	 * D_SpriteDrawSpans), and the GPU paths (param-tri aliases, param-z
	 * sprites) are ring-ordered after the world's z writes. Entity
	 * transform/cull/pack overlaps the GPU world fill instead. */

	if (R_PROF) r_prof_t0 = Sys_FloatTime ();
	if (!d_mf_on)
		R_DrawEntitiesOnList ();
	if (R_PROF) r_t_alias = Sys_FloatTime () - r_prof_t0;
	if (R_PROF && d_mf_on)
	{
		r_t_alias = r_t_models;
		r_t_edges -= r_t_models;
	}

	extern int pq_noz_mode;
	pq_noz_mode = 1;
	if (R_PROF) r_prof_t0 = Sys_FloatTime ();
	R_DrawViewModel ();
	if (R_PROF) r_t_view = Sys_FloatTime () - r_prof_t0;
	pq_noz_mode = 0;

	/* D_StartParticles retires the queue for the particle loop; frames that
	 * draw none keep overlapping the GPU. */
	if (R_PROF) r_prof_t0 = Sys_FloatTime ();
	if (r_drawparticles.value)
		R_DrawParticles ();
	if (R_PROF) r_t_part = Sys_FloatTime () - r_prof_t0;


	if (R_PROF) r_prof_t0 = Sys_FloatTime ();
	if (r_dowarp)
		D_WarpScreen ();
	if (R_PROF) r_t_warp = Sys_FloatTime () - r_prof_t0;

	V_SetContentsColor (r_viewleaf->contents);

	if (r_reportsurfout.value && r_outofsurfaces)
		Con_Printf ("Short %d surfaces\n", r_outofsurfaces);

	if (r_reportedgeout.value && r_outofedges)
		Con_Printf ("Short roughly %d edges\n", r_outofedges * 2 / 3);


	/* Queue z-buffer clear for the next frame.  VID_Update places the flip
	 * after this command, so the next frame's wait-sync also retires the
	 * clear without a separate CPU-side memset. */
	if (d_mf_on)
		D_ModelsClearDepth ();
	else
		of_emit_clear(OF_EMIT_CLEAR_DEPTH, 0, 0);
}

void R_RenderView (void)
{
	int		dummy;
	int		delta;
	
	delta = (byte *)&dummy - r_stack_start;
	if (delta < -10000 || delta > 10000)
		Sys_Error ("R_RenderView: called without enough stack");

	if ( Hunk_LowMark() & 3 )
		Sys_Error ("Hunk is missaligned");

	if ( (long)(&dummy) & 3 )
		Sys_Error ("Stack is missaligned");

	if ( (long)(&r_warpbuffer) & 3 )
		Sys_Error ("Globals are missaligned");

	R_RenderView_ ();
}

/*
================
R_InitTurb
================
*/
void R_InitTurb (void)
{
	int		i;
	
	for (i=0 ; i<(SIN_BUFFER_SIZE) ; i++)
	{
		sintable[i] = AMP + sinf(i*3.14159*2/CYCLE)*AMP;
		intsintable[i] = AMP2 + sinf(i*3.14159*2/CYCLE)*AMP2;	// AMP2, not 20
	}
}
