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
// d_part.c: software driver module for drawing particles

#include "quakedef.h"
#include "d_local.h"
#include "of_emit.h"

extern int pq_gpu_zwrite_pending;


/*
==============
D_EndParticles
==============
*/
void D_EndParticles (void)
{
// not used by software driver
}


/*
==============
D_StartParticles
==============
*/
static int	d_particles_sync;	/* the particle loop has not waited for the GPU yet */

void D_StartParticles (void)
{
	d_particles_sync = 1;
}


/*
==============
D_SyncParticles

Called for the first particle that passes the clipping
==============
*/
static void __attribute__((noinline, cold)) D_SyncParticles (void)
{
	d_particles_sync = 0;
	/* Particles z-test and write both buffers from the CPU, so every queued
	 * command has to retire, not just the ones that write z: the viewmodel's
	 * color-only spans carry no z and would otherwise paint over the
	 * particles whenever the GPU is running behind. */
	of_emit_prepare_framebuffer_for_cpu();
	pq_gpu_zwrite_pending = 0;
}


#if	!id386

/*
==============
D_DrawParticle
==============
*/
PQ_HOT void D_DrawParticle (particle_t *pparticle)
{
	vec3_t	local, transformed;
	float	zi;
	short	*pz;
	byte	*pdest;
	int		i, izi, pix, rows, row, u, v;

// transform point
	VectorSubtract (pparticle->org, r_origin, local);

	transformed[0] = DotProduct(local, r_pright);
	transformed[1] = DotProduct(local, r_pup);
	transformed[2] = DotProduct(local, r_ppn);		

	if (transformed[2] < PARTICLE_Z_CLIP)
		return;

// project the point
// FIXME: preadjust xcenter and ycenter
	zi = 1.0f / transformed[2];
	u = (int)(xcenter + zi * transformed[0] + 0.5f);
	v = (int)(ycenter - zi * transformed[1] + 0.5f);

	if ((v > d_vrectbottom_particle) || 
		(u > d_vrectright_particle) ||
		(v < d_vrecty) ||
		(u < d_vrectx))
	{
		return;
	}

	if (__builtin_expect(d_particles_sync, 0))
		D_SyncParticles ();

	pz = d_pzbuffer + (d_zwidth * v) + u;
// d_viewbuffer is the uncached FB alias — direct stores, no cache work
	pdest = (byte *)d_viewbuffer + d_scantable[v] + u;
	izi = (int)(zi * 0x8000);

	byte color = (byte)pparticle->color;

	pix = izi >> d_pix_shift;

	if (pix < d_pix_min)
		pix = d_pix_min;
	else if (pix > d_pix_max)
		pix = d_pix_max;

	rows = pix << d_y_aspect_shift;
	for (row=0 ; row<rows ; row++, pz += d_zwidth, pdest += screenwidth)
	{
		for (i=0 ; i<pix ; i++)
		{
			if (pz[i] <= izi)
			{
				pz[i] = izi;
				pdest[i] = color;
			}
		}
	}
}

#endif	// !id386
