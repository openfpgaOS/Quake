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
// d_surf.c: rasterization driver surface heap manager

#include "quakedef.h"
#include "d_local.h"
#include "r_local.h"
#include "of_emit.h"

float           surfscale;
qboolean        r_cache_thrash;         // set if surface cache is thrashing

/* [surf] trace: rebuild time + count, accumulated only on the miss path */
extern cvar_t   host_speeds;
extern float    r_t_surfcache;
extern int      r_c_surfmiss;

int                                     sc_size;
surfcache_t                     *sc_rover, *sc_base;

/* vid_of.c: counts GPU drains, so a block whose gpu_epoch still matches it
 * may be the texture source of a command the GPU has not run yet. */
extern unsigned of_emit_retire_epoch;

#define GUARDSIZE       4

/*
=================
D_SCSyncGpu

Retire the queued commands that sample this block before the CPU rebuilds
its texels: same address, new contents, so the GPU must be past them and its
texture cache must not hold the old texels either.
=================
*/
static void D_SCSyncGpu (surfcache_t *c)
{
	if (c->gpu_epoch != of_emit_retire_epoch)
		return;
	of_emit_finish ();
	of_emit_texture_cache_flush ();
}

/*
 * Light animations: a surface has a block for each of its light levels, the
 * last used one first.  The animations of the game have 2 to 26 levels.
 */
#define SC_MAXVERSIONS	26
#define SC_WRAPFRAMES	300		/* the ring should last at least this long */
static int	sc_versions = SC_MAXVERSIONS;
static int	sc_wrapframe;

/* Take a block out of its chain: whoever points to it now points past it. */
static void D_SCUnlink (surfcache_t *c)
{
	if (!c->owner)
		return;
	*c->owner = c->nextver;
	if (c->nextver)
		c->nextver->owner = c->owner;
	c->owner = NULL;
	c->nextver = NULL;
}

static void D_SCLinkFirst (surfcache_t *c, surfcache_t **spot)
{
	c->nextver = *spot;
	if (c->nextver)
		c->nextver->owner = &c->nextver;
	c->owner = spot;
	*spot = c;
}

/* The ring starts again.  If that happens too often there is no room for so
 * many levels. */
static void D_SCWrapped (void)
{
	if (r_framecount - sc_wrapframe < SC_WRAPFRAMES && sc_versions > 1)
		sc_versions >>= 1;
	sc_wrapframe = r_framecount;
}

int     D_SurfaceCacheForRes (int width, int height)
{
	int             size, pix;

	if (COM_CheckParm ("-surfcachesize"))
	{
		size = Q_atoi(com_argv[COM_CheckParm("-surfcachesize")+1]) * 1024;
		return size;
	}
	
	size = SURFCACHE_SIZE_AT_320X200;

	pix = width*height;
	if (pix > 64000)
		size += (pix-64000)*3;
		

	return size;
}

void D_CheckCacheGuard (void)
{
	byte    *s;
	int             i;

	s = (byte *)sc_base + sc_size;
	for (i=0 ; i<GUARDSIZE ; i++)
		if (s[i] != (byte)i)
			Sys_Error ("D_CheckCacheGuard: failed");
}

void D_ClearCacheGuard (void)
{
	byte    *s;
	int             i;
	
	s = (byte *)sc_base + sc_size;
	for (i=0 ; i<GUARDSIZE ; i++)
		s[i] = (byte)i;
}


/*
================
D_InitCaches

================
*/
void D_InitCaches (void *buffer, int size)
{

	if (!msg_suppress_1)
		Con_Printf ("%ik surface cache\n", size/1024);

	// Align sc_base to 64-byte D-cache line boundary so that surfcache_t
	// metadata and data[] (at struct offset 64) are in separate cache lines.
	{
		unsigned int aligned = ((unsigned int)buffer + 63) & ~63;
		int lost = aligned - (unsigned int)buffer;
		sc_size = size - GUARDSIZE - lost;
		sc_base = (surfcache_t *)aligned;
	}
	sc_rover = sc_base;
	
	sc_base->next = NULL;
	sc_base->owner = NULL;
	sc_base->nextver = NULL;
	sc_base->size = sc_size;
	sc_base->gpu_dirty = 0;
	sc_base->gpu_epoch = 0;
	
	D_ClearCacheGuard ();
}


/*
==================
D_FlushCaches
==================
*/
void D_FlushCaches (void)
{
	surfcache_t     *c;
	byte *sc_end = (byte *)sc_base + sc_size;

	if (!sc_base)
		return;

	for (c = sc_base ; c ; c = c->next)
	{
		if ((byte *)c < (byte *)sc_base || (byte *)c >= sc_end)
			break;  /* corrupt next pointer - stop walking */
		if (c->owner)
		{
			/* Only dereference owner if it points to mapped memory */
			unsigned int addr = (unsigned int)c->owner;
			if ((addr >= 0x10000000u && addr < 0x14000000u) ||
			    addr < 0x00010000u ||
			    (addr >= 0x30000000u && addr < 0x31000000u))
				*c->owner = NULL;
			/* else: skip - corrupt owner would hang on unmapped address */
		}
	}

	sc_versions = SC_MAXVERSIONS;
	sc_wrapframe = r_framecount - SC_WRAPFRAMES;
	sc_rover = sc_base;
	sc_base->next = NULL;
	sc_base->owner = NULL;
	sc_base->nextver = NULL;
	sc_base->size = sc_size;
	sc_base->gpu_dirty = 0;
	sc_base->gpu_epoch = 0;
}

/*
=================
D_SCAlloc
=================
*/
surfcache_t     *D_SCAlloc (int width, int size)
{
	surfcache_t             *new;
	qboolean                wrapped_this_time;

	if ((width < 0) || (width > 256))
		Sys_Error ("D_SCAlloc: bad cache width %d\n", width);

	if ((size <= 0) || (size > 0x10000))
		Sys_Error ("D_SCAlloc: bad cache size %d\n", size);
	
	size = (int)&((surfcache_t *)0)->data[size];
	size += 64;  /* guard padding: absorb HW surface block overrun */
	size = (size + 63) & ~63;  /* 64-byte align: keep metadata/data in separate cache lines */
	if (size > sc_size)
		Sys_Error ("D_SCAlloc: %i > cache size",size);

// if there is not size bytes after the rover, reset to the start
	wrapped_this_time = false;

	if ( !sc_rover || (byte *)sc_rover - (byte *)sc_base > sc_size - size)
	{
		if (sc_rover)
		{
			wrapped_this_time = true;
			D_SCWrapped ();
		}
		sc_rover = sc_base;
	}
		
// colect and free surfcache_t blocks until the rover block is large enough
	new = sc_rover;
	D_SCSyncGpu (new);
	D_SCUnlink (new);
	
	while (new->size < size)
	{
	// free another
		sc_rover = sc_rover->next;
		if (!sc_rover)
			Sys_Error ("D_SCAlloc: hit the end of memory");
		D_SCSyncGpu (sc_rover);
		D_SCUnlink (sc_rover);
			
		new->size += sc_rover->size;
		new->next = sc_rover->next;
	}

// create a fragment out of any leftovers
	if (new->size - size > 256)
	{
		sc_rover = (surfcache_t *)( (byte *)new + size);
		sc_rover->size = new->size - size;
		sc_rover->next = new->next;
		sc_rover->width = 0;
		sc_rover->owner = NULL;
		sc_rover->nextver = NULL;
		sc_rover->gpu_dirty = 0;
		sc_rover->gpu_epoch = 0;
		new->next = sc_rover;
		new->size = size;
	}
	else
		sc_rover = new->next;
	
	new->width = width;
	new->gpu_dirty = 0;
	new->gpu_epoch = 0;
// DEBUG
	if (width > 0)
		new->height = (size - sizeof(*new) + sizeof(new->data)) / width;

	new->owner = NULL;              // should be set properly after return
	new->nextver = NULL;

	if (d_roverwrapped)
	{
		if (wrapped_this_time || (sc_rover >= d_initial_rover))
			r_cache_thrash = true;
	}
	else if (wrapped_this_time)
	{       
		d_roverwrapped = true;
	}

D_CheckCacheGuard ();   // DEBUG
	return new;
}


/*
=================
D_SCDump
=================
*/
void D_SCDump (void)
{
	surfcache_t             *test;

	for (test = sc_base ; test ; test = test->next)
	{
		if (test == sc_rover)
			Sys_Printf ("ROVER:\n");
		printf ("%p : %i bytes     %i width\n",test, test->size, test->width);
	}
}

//=============================================================================

// if the num is not a power of 2, assume it will not repeat

int     MaskForNum (int num)
{
	if (num==128)
		return 127;
	if (num==64)
		return 63;
	if (num==32)
		return 31;
	if (num==16)
		return 15;
	return 255;
}

int D_log2 (int num)
{
	int     c;
	
	c = 0;
	
	while (num>>=1)
		c++;
	return c;
}

//=============================================================================

/*
================
D_CacheSurface
================
*/
/*
================
D_GpuLightSurface

T6 fast path: instead of running R_DrawSurfaceBlock8_mipN to bake
lightmap × texture × colormap into a 2 MB CPU surface cache, point
the GPU directly at the raw mip texture and submit spans with
OF_EMIT_COLORMAP + a per-surface light byte. The GPU then does
`colormap[light * 256 + texel]` per pixel in hardware.

The CPU still runs R_BuildLightMap to know what light to send, but
that's ~324 entries per surface vs the ~thousands of texels the block
drawer would touch. Big net win when the surface cache would have
missed; small loss vs a hot cache hit (we always rebuild lightmap
here, no surface-level cache).

Sets cacheblock + cachewidth and returns a colormap row index in [0,63]
for the span loop to embed in OF_EMIT_COLORMAP spans.

Loses intra-surface lightmap variation — every pixel of the surface
gets the same row 0 lightmap value. That's the "simple variant" T6
tradeoff. Fix later by tessellating world surfaces into smaller
triangles that ride the GPU's per-vertex Gouraud light path, once the
gateware perspective + Gouraud-colormap chain is verified on hw.
================
*/
PQ_HOT byte D_GpuLightSurface (msurface_t *surface, int miplevel)
{
	texture_t *mt = R_TextureAnimation (surface->texinfo->texture);

	r_drawsurf.texture     = mt;
	r_drawsurf.lightadj[0] = d_lightstylevalue[surface->styles[0]];
	r_drawsurf.lightadj[1] = d_lightstylevalue[surface->styles[1]];
	r_drawsurf.lightadj[2] = d_lightstylevalue[surface->styles[2]];
	r_drawsurf.lightadj[3] = d_lightstylevalue[surface->styles[3]];
	r_drawsurf.surfmip     = miplevel;
	r_drawsurf.surf        = surface;
	r_drawsurf.surfwidth   = surface->extents[0] >> miplevel;
	r_drawsurf.surfheight  = surface->extents[1] >> miplevel;
	r_drawsurf.rowbytes    = r_drawsurf.surfwidth;

	R_BuildLightMap ();

	/* Raw mip texture, not a built cache block.  The GPU base address comes from
	 * the texture manager: when fast textures are active it's a CRAM1 byte offset
	 * (the texels were uploaded there at map load — no CPU cache to clean);
	 * otherwise it's the SDRAM address, which needs the robust clean once. */
	cachewidth = mt->width >> miplevel;
	if (of_emit_fasttex_active ())
	{
		cacheblock = (pixel_t *)(uintptr_t)
			(mt->gpu_tex_addr + (mt->offsets[miplevel] - mt->offsets[0]));
	}
	else
	{
		cacheblock = (pixel_t *)((byte *)mt + mt->offsets[miplevel]);
		of_emit_cache_clean_once (cacheblock,
			(uint32_t)(cachewidth * (mt->height >> miplevel)));
	}
	pq_world_tex_w_mask = (uint16_t)(cachewidth - 1);
	pq_world_tex_h_mask = (uint16_t)((mt->height >> miplevel) - 1);
	pq_world_tex_s_offset = (surface->texturemins[0] * 65536) >> miplevel;
	pq_world_tex_t_offset = (surface->texturemins[1] * 65536) >> miplevel;

	/* blocklights[0] is post-bound/inverted/shifted into the same
	 * 8.8 range used by alias light (range [64..16320]); >> 8 maps
	 * to colormap rows [0..63] same as `(llight & 0xFF00) >> 8` in
	 * the original CPU walk. Pick the top-left lightmap entry as a
	 * representative — for surfaces with uniform lighting this is
	 * exact; for those with strong shadow gradients it's the simple-
	 * variant tradeoff. */
	int lt = (int)(blocklights[0] >> 8);
	if (lt < 0)  lt = 0;
	if (lt > 63) lt = 63;
	return (byte)lt;
}


PQ_FASTTEXT surfcache_t *D_CacheSurface (msurface_t *surface, int miplevel)
{
	surfcache_t     *cache, *c, **spot;
	int             versions;

	r_drawsurf.texture = R_TextureAnimation (surface->texinfo->texture);
	r_drawsurf.lightadj[0] = d_lightstylevalue[surface->styles[0]];
	r_drawsurf.lightadj[1] = d_lightstylevalue[surface->styles[1]];
	r_drawsurf.lightadj[2] = d_lightstylevalue[surface->styles[2]];
	r_drawsurf.lightadj[3] = d_lightstylevalue[surface->styles[3]];
	
//
// see if the cache holds apropriate data
//
	spot = &surface->cachespots[miplevel];
	cache = *spot;

	if (cache && !cache->dlight && surface->dlightframe != r_framecount
			&& cache->texture == r_drawsurf.texture
			&& cache->lightadj[0] == r_drawsurf.lightadj[0]
			&& cache->lightadj[1] == r_drawsurf.lightadj[1]
			&& cache->lightadj[2] == r_drawsurf.lightadj[2]
			&& cache->lightadj[3] == r_drawsurf.lightadj[3] )
		return cache;

//
// the light or the texture has changed: is there a block from the last time?
// If not, take a new one, or the one that was not used for longest if the
// surface has enough of them.  A block with a dynamic light is used again.
//
	if (cache && !cache->dlight && surface->dlightframe != r_framecount)
	{
		versions = 1;
		for (c = cache->nextver ; c ; c = c->nextver)
		{
			versions++;
			cache = c;
			if (!c->dlight
				&& c->texture == r_drawsurf.texture
				&& c->lightadj[0] == r_drawsurf.lightadj[0]
				&& c->lightadj[1] == r_drawsurf.lightadj[1]
				&& c->lightadj[2] == r_drawsurf.lightadj[2]
				&& c->lightadj[3] == r_drawsurf.lightadj[3])
			{
				D_SCUnlink (c);
				D_SCLinkFirst (c, spot);
				return c;
			}
		}
		if (versions < sc_versions)
			cache = NULL;
		else
		{
			D_SCUnlink (cache);
			D_SCLinkFirst (cache, spot);
		}
	}

	/* miss path — rebuild the lit surface block ([surf] cache bucket) */
	float _ts = host_speeds.value ? Sys_FloatTime () : 0;

//
// determine shape of surface
//
	surfscale = 1.0f / (float)(1<<miplevel);
	r_drawsurf.surfmip = miplevel;
	r_drawsurf.surfwidth = surface->extents[0] >> miplevel;
	r_drawsurf.rowbytes = r_drawsurf.surfwidth;
	r_drawsurf.surfheight = surface->extents[1] >> miplevel;
	
//
// allocate memory if needed
//
	if (!cache)     // if a texture just animated, don't reallocate it
	{
		cache = D_SCAlloc (r_drawsurf.surfwidth,
						   r_drawsurf.surfwidth * r_drawsurf.surfheight);
		D_SCLinkFirst (cache, spot);
		cache->mipscale = surfscale;
	}
	else
	{
	// relighting an animated or dlit block: the GPU may still owe a read
	// of the texels this rebuild is about to replace
		D_SCSyncGpu (cache);
	}

	if (surface->dlightframe == r_framecount)
		cache->dlight = 1;
	else
		cache->dlight = 0;

	r_drawsurf.surfdat = (pixel_t *)cache->data;
	
	cache->texture = r_drawsurf.texture;
	cache->lightadj[0] = r_drawsurf.lightadj[0];
	cache->lightadj[1] = r_drawsurf.lightadj[1];
	cache->lightadj[2] = r_drawsurf.lightadj[2];
	cache->lightadj[3] = r_drawsurf.lightadj[3];

//
// draw and light the surface texture
//
	r_drawsurf.surf = surface;

	c_surf++;

	/* Ordering fence: ensure CPU metadata stores complete before MMIO stores
	 * in R_DrawSurface.  No fence.i needed: surfcache_t is padded so data[]
	 * starts at a 64-byte cache line boundary, so CPU metadata writes and
	 * HW pixel writes never share a cache line. */
	__asm__ volatile("fence");

	R_DrawSurface ();

	cache->gpu_dirty = 1;

#if HW_SURFBLOCK_ACCEL
	/* Wait for VLIW to finish writing surface cache to SDRAM, then
	 * invalidate D-cache lines so CPU sees fresh data when reading textures. */
	span_wait();
	dcache_flush_lines((unsigned int)cache->data,
	                   r_drawsurf.surfwidth * r_drawsurf.surfheight);
	cache->gpu_dirty = 0;
#endif

	if (host_speeds.value)
	{
		r_t_surfcache += Sys_FloatTime () - _ts;
		r_c_surfmiss++;
	}

	return surface->cachespots[miplevel];
}
