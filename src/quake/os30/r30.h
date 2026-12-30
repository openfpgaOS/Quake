#define TEX_LIGHTMAPS	1024	/* OFGL_TEXNUM_LIGHTMAPS */
#define TEX_SKINS		1500
#define TEX_PICS		2200
#define TEX_GLOW		2700
extern unsigned q30_colors[256], q30_skincolors[256];
extern unsigned q30_glow[256];		/* only the colours that the dark leaves alone */
void Draw_End2D (void);
/* gamma: (texel x light)^g = texel^g x light^g, so each side has its own */
extern float q30_gamma;
extern unsigned char q30_light[256], q30_model[256];
extern int q30_generation;
void R30_Reload (void);
void Draw_Reload (void);
extern unsigned char q30_corner[256];	/* light at a corner, for textures 1.5 x as bright */
extern float q30_scale;			/* pixels per unit of vid.width */
void OFGL_UseLightUnit (int on);
