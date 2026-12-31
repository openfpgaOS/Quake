/* Engine services for Quake 2's GL layer. A setting is 0/1 by default as in
 * Quake 2; "-name value" on the command line changes it. */
#include "quakedef.h"
typedef struct { char name[32]; float value; } q30_cvar_t;
static q30_cvar_t q30_cvars[48];
static int q30_numcvars;
/* the command line wins over what is set here before the first Q30_CvarGet */
q30_cvar_t *Q30_CvarGet (const char *name, const char *value, int flags)
{
	char arg[40]; int i;
	for (i=0 ; i<q30_numcvars ; i++)
		if (!strcmp (q30_cvars[i].name, name)) return &q30_cvars[i];
	if (q30_numcvars == 48) Sys_Error ("Q30_CvarGet: too many");
	strcpy (q30_cvars[i].name, name);
	snprintf (arg, sizeof(arg), "-%s", name);
	flags = COM_CheckParm (arg);
	q30_cvars[i].value = Q_atof (flags && flags+1 < com_argc ? com_argv[flags+1] : (char *)value);
	return &q30_cvars[q30_numcvars++];
}
void Q30_CvarSet (const char *name, const char *value) { Q30_CvarGet (name, value, 0)->value = Q_atof ((char *)value); }
void Q30_Printf (const char *fmt, ...)
{
	va_list ap; char b[512];
	va_start (ap, fmt); vsnprintf (b, sizeof(b), fmt, ap); va_end (ap); Sys_Printf ("%s", b);
}
void Q30_Error (int code, const char *fmt, ...)
{
	va_list ap; char b[512];
	va_start (ap, fmt); vsnprintf (b, sizeof(b), fmt, ap); va_end (ap); Sys_Error ("%s", b);
}
