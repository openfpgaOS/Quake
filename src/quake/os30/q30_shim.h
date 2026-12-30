/* What Quake 2's GL layer (of_gl1.c, of_emit_q2.c) expects of its engine. */
#ifndef Q30_SHIM_H
#define Q30_SHIM_H
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
typedef unsigned char byte;
typedef int qboolean;
#ifndef true
#define true 1
#define false 0
#endif
typedef struct { char name[32]; float value; } q30_cvar_t;
#define cvar_t q30_cvar_t
#define CVAR_ARCHIVE 1
#define ERR_FATAL 0
#define ERR_DROP 1
q30_cvar_t *Q30_CvarGet (const char *name, const char *value, int flags);
void Q30_CvarSet (const char *name, const char *value);
void Q30_Printf (const char *fmt, ...);
void Q30_Error (int code, const char *fmt, ...);
#define Cvar_Get Q30_CvarGet
#define Cvar_Set Q30_CvarSet
#define Com_Printf Q30_Printf
#define Com_Error Q30_Error
#endif
