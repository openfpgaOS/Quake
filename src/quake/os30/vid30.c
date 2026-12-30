/* os30 prototype: the picture is of_gl1.c's. */
#include "quakedef.h"
#include "d_local.h"
#include "openfpga/of_world.h"
#include "r30.h"
#undef bound
#define bound(a,b,c) ((b) < (a) ? (a) : (b) > (c) ? (c) : (b))
#ifndef min
#define min(a,b) ((a) < (b) ? (a) : (b))
#endif
viddef_t vid;
unsigned short d_8to16table[256];
unsigned d_8to24table[256];
int RI_InitContext (void *win);
void RI_EndFrame (void);
void RI_ShutdownContext (void);
int OFGL_BufferIndex (void);
int OFGL_PictureWidth (void);
void (*vid_menudrawfn)(void);
void (*vid_menukeyfn)(int key);

float q30_gamma;
unsigned q30_glow[256];
unsigned char q30_light[256], q30_model[256], q30_corner[256];
float q30_scale = 1;
extern cvar_t v_gamma;
static int Gamma (float f)
{	/* BuildGammaTable */
	int v = q30_gamma == 1 ? f + 0.5f : 255 * powf ((f + 0.5f) / 255.5f, q30_gamma) + 0.5f;
	return bound (0, v, 255);
}
void VID_SetPalette (unsigned char *p)
{
	int i;
	float up;
	if (q30_gamma == v_gamma.value) return;		/* the tints are made by the GPU */
	q30_gamma = v_gamma.value;
	up = powf (1.5f, q30_gamma);
	for (i=0 ; i<256 ; i++, p += 3)
	{
		int r = Gamma (p[0]), g = Gamma (p[1]), b = Gamma (p[2]);
		d_8to24table[i] = q30_colors[i] = r | g<<8 | b<<16 | 0xff000000u;
		d_8to16table[i] = (r>>3)<<11 | (g>>2)<<5 | b>>3;
		/* model light goes up to 1.5 x the texel, wall light up to 2 x */
		r = r*up; g = g*up; b = b*up;
		q30_skincolors[i] = min (r, 255) | min (g, 255)<<8 | min (b, 255)<<16 | 0xff000000u;
		q30_glow[i] = i >= 256 - vid.fullbright ? q30_colors[i] : 0;
		q30_light[i] = min (255, 127.5f * powf (i / 128.0f, q30_gamma) + 0.5f);
		q30_corner[i] = min (255, 255 * powf (i / 192.0f, q30_gamma) + 0.5f);
		q30_model[i] = 255 * powf (i / 255.0f, q30_gamma) + 0.5f;
	}
	Draw_Reload ();
	R30_Reload ();
}
void VID_ShiftPalette (unsigned char *p) {}
void VID_Init (unsigned char *palette)
{
	int marker;
	static byte dummy[64];
	vid.width = vid.conwidth = 320; vid.height = vid.conheight = 240;
	vid.rowbytes = vid.conrowbytes = 320;
	vid.maxwarpwidth = 320; vid.maxwarpheight = 240;
	vid.aspect = 1; vid.numpages = 3;
	vid.colormap = host_colormap;
	marker = vid.colormap[VID_GRADES * 256];
	vid.fullbright = marker < 128 ? marker : 256 - marker;
	vid.buffer = vid.conbuffer = dummy;
	VID_SetPalette (palette);
	if (!RI_InitContext (NULL)) Sys_Error ("VID_Init: no os30 GPU");
	q30_scale = OFGL_PictureWidth () / 320.0f;
}
void VID_Shutdown (void) { RI_ShutdownContext (); }
void VID_Update (vrect_t *rects) { VID_SetPalette (host_basepal); Draw_End2D (); RI_EndFrame (); }
void VID_WaitSync (void) {}
int VID_SyncFrame (void) { return 0; }
int VID_CurrentBufferIndex (void) { return OFGL_BufferIndex (); }
void of_emit_prepare_framebuffer_for_cpu (void) { OFGL_WorldStorageRelease (); }
void of_emit_cache_clean_forget (const void *a, unsigned n) {}
