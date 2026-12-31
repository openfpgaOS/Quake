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
void R30_NewContext (void);
void Draw_Reload (void);
extern unsigned char q30_corner[256];	/* light at a corner, for textures 1.5 x as bright */
extern float q30_scale;			/* pixels per unit of vid.width */
void OFGL_UseLightUnit (int on);
#define TEX_SPRITES		3700
#define TEX_PARTICLE	3780
#define TEX_SKYFRONT	3790
#define TEX_TURB		3840	/* 32 pictures per liquid */
#define MAX_TURB		7
typedef struct { float org[3]; int color; float alpha; } part30_t;
#define MAX_PARTS30	2048
extern part30_t r30_parts[MAX_PARTS30];
extern int r30_numparts;
