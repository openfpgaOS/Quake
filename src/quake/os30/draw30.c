/* os30 prototype: status bar, text and menus as pictures through of_gl1.c. */
#include "quakedef.h"
#include "d_local.h"
#include <glad/glad.h>
#include "openfpga/of_world.h"
#include "r30.h"

qpic_t	*draw_disc;
static qpic_t *draw_backtile;
static byte	*draw_chars;
static int	in2d, chartex, nexttex = TEX_PICS;
static float d2_xy[8], d2_st[8];

#define PICS 1024
static struct { const void *pic; unsigned short tex, w, h; } pics[PICS];

void Draw_End2D (void) { in2d = 0; }
static void Begin2D (void)
{
	if (in2d) return;
	in2d = 1;
	glViewport (0, 0, vid.width * q30_scale, vid.height * q30_scale);
	glMatrixMode (GL_PROJECTION); glLoadIdentity (); glOrthof (0, vid.width * q30_scale, vid.height * q30_scale, 0, -99999, 99999);
	glMatrixMode (GL_MODELVIEW); glLoadIdentity ();
	glDisable (GL_DEPTH_TEST); glDisable (GL_CULL_FACE); glDisable (GL_BLEND);
	glEnable (GL_TEXTURE_2D); glColor4f (1, 1, 1, 1);
	glDisableClientState (GL_COLOR_ARRAY);
	glEnableClientState (GL_VERTEX_ARRAY); glEnableClientState (GL_TEXTURE_COORD_ARRAY);
	glVertexPointer (2, GL_FLOAT, 0, d2_xy); glTexCoordPointer (2, GL_FLOAT, 0, d2_st);
}
/* in pixels: of_gl1.c copies pictures that are 1 or 2 pixels per texel */
static void Quad (float x, float y, float w, float h, float s, float t, float s2, float t2)
{
	x *= q30_scale; y *= q30_scale; w *= q30_scale; h *= q30_scale;
	d2_xy[0] = d2_xy[6] = x; d2_xy[1] = d2_xy[3] = y; d2_xy[2] = d2_xy[4] = x+w; d2_xy[5] = d2_xy[7] = y+h;
	d2_st[0] = d2_st[6] = s; d2_st[1] = d2_st[3] = t; d2_st[2] = d2_st[4] = s2; d2_st[5] = d2_st[7] = t2;
	glDrawArrays (GL_TRIANGLE_FAN, 0, 4);
}
static int Upload (int tex, int w, int h, const byte *data, const unsigned *colors)
{
	glBindTexture (GL_TEXTURE_2D, tex);
	OFGL_TexImage8 (w, h, data, colors);
	return tex;
}
/* force: the picture at this address was loaded again */
static int PicTex (qpic_t *pic, int force)
{
	unsigned i = ((uintptr_t)pic >> 3) * 2654435761u >> 22, colors[256];
	while (pics[i].pic && pics[i].pic != pic) i = (i + 1) & (PICS - 1);
	if (!pics[i].pic) { pics[i].pic = pic; pics[i].tex = nexttex++; force = 1; }
	if (pics[i].w != pic->width || pics[i].h != pic->height) force = 1;
	if (!force) return pics[i].tex;
	pics[i].w = pic->width; pics[i].h = pic->height;
	memcpy (colors, q30_colors, sizeof(colors)); colors[255] = 0;
	return Upload (pics[i].tex, pic->width, pic->height, pic->data, colors);
}

typedef struct { char name[MAX_QPATH]; cache_user_t cache; } cachepic_t;
static cachepic_t menu_cachepics[128];
static int menu_numcachepics;

qpic_t *Draw_PicFromWad (char *name) { return W_GetLumpName (name); }
qpic_t *Draw_CachePic (char *path)
{
	cachepic_t *p; int i; qpic_t *dat;
	for (p=menu_cachepics, i=0 ; i<menu_numcachepics ; p++, i++) if (!strcmp (path, p->name)) break;
	if (i == menu_numcachepics) { if (++menu_numcachepics > 128) Sys_Error ("Draw_CachePic: full"); strcpy (p->name, path); }
	if ((dat = Cache_Check (&p->cache))) return dat;
	COM_LoadCacheFile (path, &p->cache);
	if (!(dat = p->cache.data)) Sys_Error ("Draw_CachePic: failed to load %s", path);
	SwapPic (dat);
	PicTex (dat, 1);
	return dat;
}
void Draw_Init (void)
{
	unsigned colors[256];
	draw_chars = W_GetLumpName ("conchars");
	draw_disc = W_GetLumpName ("disc");
	draw_backtile = W_GetLumpName ("backtile");
	memcpy (colors, q30_colors, sizeof(colors)); colors[0] = 0;
	if (!chartex) chartex = nexttex++;
	Upload (chartex, 128, 128, draw_chars, colors);
}
void Draw_Reload (void) { int i; for (i=0 ; i<PICS ; i++) pics[i].w = 0; if (chartex) Draw_Init (); }
void Draw_Character (int x, int y, int num)
{
	num &= 255;
	if (y <= -8 || num == 32) return;
	Begin2D ();
	glBindTexture (GL_TEXTURE_2D, chartex);
	Quad (x, y, 8, 8, (num&15)*0.0625f, (num>>4)*0.0625f, (num&15)*0.0625f+0.0625f, (num>>4)*0.0625f+0.0625f);
}
void Draw_StringLen (int x, int y, char *str, int len) { for ( ; len > 0 && *str ; len--, x += 8) Draw_Character (x, y, *str++); }
void Draw_String (int x, int y, char *str) { for ( ; *str ; x += 8) Draw_Character (x, y, *str++); }
void Draw_DebugChar (char num) {}
void Draw_TransPic (int x, int y, qpic_t *pic)
{
	Begin2D ();
	glBindTexture (GL_TEXTURE_2D, PicTex (pic, 0));
	Quad (x, y, pic->width, pic->height, 0, 0, 1, 1);
}
void Draw_Pic (int x, int y, qpic_t *pic) { Draw_TransPic (x, y, pic); }
void Draw_TransPicTranslate (int x, int y, qpic_t *pic, byte *translation) { Draw_TransPic (x, y, pic); }
void Draw_ConsoleBackground (int lines)
{
	qpic_t *c = Draw_CachePic ("gfx/conback.lmp");
	Begin2D ();
	glBindTexture (GL_TEXTURE_2D, PicTex (c, 0));
	Quad (0, 0, vid.width, lines, 0, 1 - lines / (float)vid.height, 1, 1);
}
void Draw_TileClear (int x, int y, int w, int h)
{
	int i, j;
	Begin2D ();
	glBindTexture (GL_TEXTURE_2D, PicTex (draw_backtile, 0));
	for (j=y ; j<y+h ; j = (j & ~63) + 64)
		for (i=x ; i<x+w ; i = (i & ~63) + 64)
		{
			int cw = 64 - (i & 63), ch = 64 - (j & 63);
			if (cw > x+w-i) cw = x+w-i;
			if (ch > y+h-j) ch = y+h-j;
			Quad (i, j, cw, ch, (i&63)/64.0f, (j&63)/64.0f, ((i&63)+cw)/64.0f, ((j&63)+ch)/64.0f);
		}
}
void Draw_Fill (int x, int y, int w, int h, int c)
{
	Begin2D ();
	glDisable (GL_TEXTURE_2D);
	glColor4f ((q30_colors[c]&255)/255.0f, (q30_colors[c]>>8&255)/255.0f, (q30_colors[c]>>16&255)/255.0f, 1);
	Quad (x, y, w, h, 0, 0, 1, 1);
	glColor4f (1, 1, 1, 1); glEnable (GL_TEXTURE_2D);
}
void Draw_FadeScreen (void)
{
	Begin2D ();
	glEnable (GL_BLEND); glDisable (GL_TEXTURE_2D); glColor4f (0, 0, 0, 0.7f);
	Quad (0, 0, vid.width, vid.height, 0, 0, 1, 1);
	glColor4f (1, 1, 1, 1); glEnable (GL_TEXTURE_2D); glDisable (GL_BLEND);
	Sbar_Changed ();
}
void Draw_BeginDisc (void) {}
void Draw_EndDisc (void) {}
