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
void Q30_CvarSet (const char *name, const char *value);
int Sys_SavedSetting (const char *name, char *value, int size);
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
/* 1: 640x480, 0: 320x240. Saved with the other settings; "-of_mode 0|1" on
 * the command line wins until the menu changes it. */
cvar_t vid_480p = {"vid_480p", "0", true};
static int q30_mode;		/* what is on the screen */
static int q30_forced;		/* by the command line */
static void Mode (int mode)
{
	Q30_CvarSet ("of_mode", mode ? "1" : "0");
	if (!RI_InitContext (NULL)) Sys_Error ("no picture from the os30 GPU");
	q30_scale = OFGL_PictureWidth () / 320.0f;
	q30_mode = OFGL_PictureWidth () > 320;
}
int VID_480p (void) { return q30_mode; }
void VID_Set480p (int on) { q30_forced = 0; Cvar_SetValue ("vid_480p", on ? 1 : 0); }
/* between two pictures: new buffers, and everything that the GPU holds again */
static void VID_CheckMode (void)
{
	int want = vid_480p.value != 0;
	if (q30_forced || want == q30_mode) return;
	OFGL_WorldStorageRelease ();
	RI_ShutdownContext ();
	Mode (want);
	if (want != q30_mode) Cvar_SetValue ("vid_480p", q30_mode);
	Draw_Reload ();
	R30_NewContext ();
	Sbar_Changed ();
	vid.recalc_refdef = 1;
}
void VID_Init (unsigned char *palette)
{
	char saved[16];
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
	Cvar_RegisterVariable (&vid_480p);
	if (Sys_SavedSetting ("vid_480p", saved, sizeof(saved))) Cvar_Set ("vid_480p", saved);
	marker = COM_CheckParm ("-of_mode");
	q30_forced = marker && marker+1 < com_argc;
	Mode (q30_forced ? Q_atoi (com_argv[marker+1]) : vid_480p.value != 0);
}
void VID_Shutdown (void) { RI_ShutdownContext (); }
void VID_Update (vrect_t *rects) { VID_SetPalette (host_basepal); Draw_End2D (); RI_EndFrame (); VID_CheckMode (); }
void VID_WaitSync (void) {}
int VID_SyncFrame (void) { return 0; }
int VID_CurrentBufferIndex (void) { return OFGL_BufferIndex (); }
void of_emit_prepare_framebuffer_for_cpu (void) { OFGL_WorldStorageRelease (); }
void of_emit_cache_clean_forget (const void *a, unsigned n) {}
