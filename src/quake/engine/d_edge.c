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
// d_edge.c

#include "quakedef.h"
#include "d_local.h"
#include "of_emit.h"
#include "sysreg_stub.h"

extern int	pq_combined_z_active;

/* [surf] trace buckets (defined in r_main.c, printed by host.c) */
extern cvar_t	host_speeds;
extern float	r_t_surfz, r_t_surfsky, r_t_surfturb;

/* Bracket a rare draw path for the [surf] trace.  Costs 2 timer ecalls
 * per *invocation* (z-fills, sky and water surfaces only) — the common
 * cache-hit + emit path stays free of measurement overhead. */
#define DS_TRACE(acc, call) do {					\
		if (host_speeds.value) {				\
			float _ts = Sys_FloatTime ();			\
			call;						\
			(acc) += Sys_FloatTime () - _ts;		\
		} else {						\
			call;						\
		}							\
	} while (0)
extern int	r_gpu_world_direct_active;
extern cvar_t	pq_gpu_world_light;


static int	miplevel;

static const float	d_mipscale_tab[4] = {1.0f, 0.5f, 0.25f, 0.125f};

float		scale_for_mip;
int			screenwidth;
int			ubasestep, errorterm, erroradjustup, erroradjustdown;
int			vstartscan;

// FIXME: should go away
extern void			R_RotateBmodel (void);
extern void			R_TransformFrustum (void);

vec3_t		transformed_modelorg;

/*
==============
D_DrawPoly

==============
*/
void D_DrawPoly (void)
{
// this driver takes spans, not polygons
}


/*
=============
D_MipLevelForScale
=============
*/
PQ_HOT int D_MipLevelForScale (float scale)
{
	int		lmiplevel;

	if (scale >= d_scalemip[0] )
		lmiplevel = 0;
	else if (scale >= d_scalemip[1] )
		lmiplevel = 1;
	else if (scale >= d_scalemip[2] )
		lmiplevel = 2;
	else
		lmiplevel = 3;

	if (lmiplevel < d_minmip)
		lmiplevel = d_minmip;

	return lmiplevel;
}


/*
==============
D_DrawSolidSurface
==============
*/

// FIXME: clean this up

void D_DrawSolidSurface (surf_t *surf, int color)
{
	espan_t	*span;

	for (span=surf->spans ; span ; span=span->pnext)
	{
		if (d_mf_on && D_ModelsCross (span->u, span->v, span->count))
		{	/* the background lies behind every model */
			int		pos = 0, start, n;

			while ((n = D_ModelsNextRun (span->u, span->v, span->count, &pos,
					0, 0, &start)) != 0)
				of_emit_clear_rect_addr((uint32_t)(uintptr_t)
					((byte *)d_viewbuffer + screenwidth * span->v + span->u + start),
					screenwidth, n, 1, (unsigned char)color);
			continue;
		}
		of_emit_clear_rect_addr((uint32_t)(uintptr_t)
			((byte *)d_viewbuffer + screenwidth * span->v + span->u),
			screenwidth, span->count, 1, (unsigned char)color);
	}
}


/*
==============
D_CalcGradients
==============
*/
PQ_FASTTEXT void D_CalcGradients (msurface_t *pface)
{
	float		mipscale;
	vec3_t		p_temp1;
	vec3_t		p_saxis, p_taxis;
	float		t;

	mipscale = d_mipscale_tab[miplevel];

	TransformVector (pface->texinfo->vecs[0], p_saxis);
	TransformVector (pface->texinfo->vecs[1], p_taxis);

	t = xscaleinv * mipscale;
	d_sdivzstepu = p_saxis[0] * t;
	d_tdivzstepu = p_taxis[0] * t;

	t = yscaleinv * mipscale;
	d_sdivzstepv = -p_saxis[1] * t;
	d_tdivzstepv = -p_taxis[1] * t;

	d_sdivzorigin = p_saxis[2] * mipscale - xcenter * d_sdivzstepu -
			ycenter * d_sdivzstepv;
	d_tdivzorigin = p_taxis[2] * mipscale - xcenter * d_tdivzstepu -
			ycenter * d_tdivzstepv;

	VectorScale (transformed_modelorg, mipscale, p_temp1);

	t = 0x10000*mipscale;
	sadjust = ((fixed16_t)(DotProduct (p_temp1, p_saxis) * 0x10000 + 0.5f)) -
			((pface->texturemins[0] << 16) >> miplevel)
			+ pface->texinfo->vecs[0][3]*t;
	tadjust = ((fixed16_t)(DotProduct (p_temp1, p_taxis) * 0x10000 + 0.5f)) -
			((pface->texturemins[1] << 16) >> miplevel)
			+ pface->texinfo->vecs[1][3]*t;

//
// -1 (-epsilon) so we never wander off the edge of the texture
//
	bbextents = ((pface->extents[0] << 16) >> miplevel) - 1;
	bbextentt = ((pface->extents[1] << 16) >> miplevel) - 1;
}


/*
==============
D_DrawSurfaces
==============
*/
PQ_HOT void D_DrawSurfaces (void)
{
	surf_t			*s;
	msurface_t		*pface;
	surfcache_t		*pcurrentcache;
	vec3_t			world_transformed_modelorg;
	vec3_t			local_modelorg;

	/* First use of the GPU and of memory it reads (surface cache, sky, warp
	 * rows) in this frame: the previous frame has to be done from here on. */
	if (VID_SyncFrame ())
		D_SetupFrame ();	/* latch the new draw buffer */

	currententity = &cl_entities[0];
	TransformVector (modelorg, transformed_modelorg);
	VectorCopy (transformed_modelorg, world_transformed_modelorg);


	/* World textures resident in the fast tier this map: the world surface pass
	 * samples CRAM1 and must be wrapped in the fast fetch domain. */
	int fasttex = of_emit_fasttex_active ();

// TODO: could preset a lot of this at mode set time
	if (r_drawflat.value)
	{
		for (s = &surfaces[1] ; s<surface_p ; s++)
		{
			if (!s->spans)
				continue;

			d_zistepu = s->d_zistepu;
			d_zistepv = s->d_zistepv;
			d_ziorigin = s->d_ziorigin;

			D_DrawSolidSurface (s, (int)s->data & 0xFF);
			DS_TRACE (r_t_surfz, D_DrawZSpans (s->spans));
		}
	}
	else
	{
		entity_t *last_bmodel_entity = NULL;
		/* World draw path: GPU triangles when r_world_tris (HW edge walker +
		 * z-test), else the raw-miptex / surface-cache span path.  When fasttex,
		 * the world surfaces sample CRAM1 — bind the fast fetch domain for them
		 * and flip back to SDRAM for sky/turbulent/alias/HUD.  tex_domain tracks
		 * that domain across the solid<->dynamic transitions. */
		int tex_domain = -1;	/* -1 unset, 0 dynamic (SDRAM), 1 static (fast) */

		for (s = &surfaces[1] ; s<surface_p ; s++)
		{
			if (!s->spans)
				continue;

			r_drawnpolycount++;

			d_zistepu = s->d_zistepu;
			d_zistepv = s->d_zistepv;
			d_ziorigin = s->d_ziorigin;

			if (s->flags & SURF_DRAWSKY)
			{
				if (fasttex && tex_domain != 0) {
					R_FlushWorldTriBatch ();
					of_emit_bind_dynamic ();
					tex_domain = 0;
				}
				if (!r_skymade)
				{
					R_MakeSky ();
				}

				DS_TRACE (r_t_surfsky, D_DrawSkyScans8 (s->spans));
			}
			else if (s->flags & SURF_DRAWBACKGROUND)
			{
				d_zistepu = 0;
				d_zistepv = 0;
				d_ziorigin = -0.9;

				if (!r_gpu_world_direct_active)
				{
					D_DrawSolidSurface (s, (int)r_clearcolor.value & 0xFF);
					if (!d_mf_on)
						DS_TRACE (r_t_surfz, D_DrawZSpans (s->spans));
				}
			}
			else if (s->flags & SURF_DRAWTURB)
			{
				if (fasttex && tex_domain != 0) {
					R_FlushWorldTriBatch ();
					of_emit_bind_dynamic ();
					tex_domain = 0;
				}
				pface = s->data;
				miplevel = 0;
				cacheblock = (pixel_t *)
						((byte *)pface->texinfo->texture +
						pface->texinfo->texture->offsets[0]);
				cachewidth = 64;

				if (s->insubmodel)
				{
					if (s->entity != last_bmodel_entity) {
						if (last_bmodel_entity) {
							currententity = &cl_entities[0];
							VectorCopy(world_transformed_modelorg, transformed_modelorg);
							VectorCopy(base_vpn, vpn);
							VectorCopy(base_vup, vup);
							VectorCopy(base_vright, vright);
							VectorCopy(base_modelorg, modelorg);
							R_TransformFrustum();
						}
						currententity = s->entity;
						VectorSubtract(r_origin, currententity->origin, local_modelorg);
						TransformVector(local_modelorg, transformed_modelorg);
						/* Update GLOBAL modelorg before R_RotateBmodel.  R_RotateBmodel
						 * rotates `modelorg` in place; without this copy, it rotates
						 * the leftover base value (r_origin) instead of (r_origin -
						 * entity_origin), giving a translation offset to any code
						 * that uses the GLOBAL modelorg later — including
						 * R_DrawSurfaceTris's VectorSubtract(world, modelorg, local).
						 * Mirrors the R_DrawBrushModel setup in r_main.c:1010. */
						VectorCopy(local_modelorg, modelorg);
						R_RotateBmodel();
						last_bmodel_entity = s->entity;
					}
				}
				else if (last_bmodel_entity)
				{
					currententity = &cl_entities[0];
					VectorCopy(world_transformed_modelorg, transformed_modelorg);
					VectorCopy(base_vpn, vpn);
					VectorCopy(base_vup, vup);
					VectorCopy(base_vright, vright);
					VectorCopy(base_modelorg, modelorg);
					R_TransformFrustum();
					last_bmodel_entity = NULL;
				}

				D_CalcGradients (pface);
				DS_TRACE (r_t_surfturb, Turbulent8 (s->spans));
				if (!pq_combined_z_active && !d_mf_on)
				{
					DS_TRACE (r_t_surfz, D_DrawZSpans (s->spans));
				}
				pq_combined_z_active = 0;
			}
			else
			{
				if (s->insubmodel)
				{
					if (s->entity != last_bmodel_entity) {
						if (last_bmodel_entity) {
							currententity = &cl_entities[0];
							VectorCopy(world_transformed_modelorg, transformed_modelorg);
							VectorCopy(base_vpn, vpn);
							VectorCopy(base_vup, vup);
							VectorCopy(base_vright, vright);
							VectorCopy(base_modelorg, modelorg);
							R_TransformFrustum();
						}
						currententity = s->entity;
						VectorSubtract(r_origin, currententity->origin, local_modelorg);
						TransformVector(local_modelorg, transformed_modelorg);
						/* Update GLOBAL modelorg before R_RotateBmodel.  R_RotateBmodel
						 * rotates `modelorg` in place; without this copy, it rotates
						 * the leftover base value (r_origin) instead of (r_origin -
						 * entity_origin), giving a translation offset to any code
						 * that uses the GLOBAL modelorg later — including
						 * R_DrawSurfaceTris's VectorSubtract(world, modelorg, local).
						 * Mirrors the R_DrawBrushModel setup in r_main.c:1010. */
						VectorCopy(local_modelorg, modelorg);
						R_RotateBmodel();
						last_bmodel_entity = s->entity;
					}
				}
				else if (last_bmodel_entity)
				{
					currententity = &cl_entities[0];
					VectorCopy(world_transformed_modelorg, transformed_modelorg);
					VectorCopy(base_vpn, vpn);
					VectorCopy(base_vup, vup);
					VectorCopy(base_vright, vright);
					VectorCopy(base_modelorg, modelorg);
					R_TransformFrustum();
					last_bmodel_entity = NULL;
				}

				pface = s->data;
				miplevel = D_MipLevelForScale (s->nearzi * scale_for_mip
				* pface->texinfo->mipadjust);

#if D_GPU_WORLD_LIGHT
				/* The triangle path requires per-vertex GPU light (no surface
				 * cache).  On the span path honor pq_gpu_world_light: 1 = sample
				 * the raw miptex with per-pixel GPU lighting (no surface cache),
				 * 0 = build the CPU surface cache. */
				int gpu_light_mode = (r_world_tris || fasttex)
					? 1
					: ((int)pq_gpu_world_light.value == 1);

				if (gpu_light_mode)
				{
					pq_world_light_mode = gpu_light_mode;
					pq_world_light = D_GpuLightSurface (pface, miplevel);
					(void)pcurrentcache;
				}
				else
#endif
				{
					pcurrentcache = D_CacheSurface (pface, miplevel);
					cacheblock = (pixel_t *)pcurrentcache->data;
					cachewidth = pcurrentcache->width;
					pq_world_light_mode = 0;
					pq_world_light = 0;
					pq_world_tex_w_mask = 0;
					pq_world_tex_h_mask = 0;
					pq_world_tex_s_offset = 0;
					pq_world_tex_t_offset = 0;
				}

				/* World surfaces sample the fast tier: route the fetch domain to it. */
				if (fasttex && tex_domain != 1) {
					of_emit_bind_static ();
					tex_domain = 1;
				}
				if (r_world_tris)
				{
					R_DrawSurfaceTris (pface, miplevel);
				}
				else
				{
					D_CalcGradients (pface);
					(*d_drawspans) (s->spans);
				}

				/* CPU-side z-fill for sprite/alias depth occlusion when the
				 * selected world draw path did not co-write compatible z. */
				if (!pq_combined_z_active && !d_mf_on)
				{
					DS_TRACE (r_t_surfz, D_DrawZSpans (s->spans));
				}
				pq_combined_z_active = 0;
			}
		}

		// Restore world state if loop ended while in bmodel state
		if (last_bmodel_entity)
		{
			currententity = &cl_entities[0];
			VectorCopy(world_transformed_modelorg, transformed_modelorg);
			VectorCopy(base_vpn, vpn);
			VectorCopy(base_vup, vup);
			VectorCopy(base_vright, vright);
			VectorCopy(base_modelorg, modelorg);
			R_TransformFrustum();
		}
	}

	if (fasttex)
	{
		/* Drain pending world geometry, then leave the GPU in the dynamic fetch
		 * domain for everything drawn after the world (alias, sprites, HUD). */
		R_FlushWorldTriBatch ();
		of_emit_bind_dynamic ();
	}
}
