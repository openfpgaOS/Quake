/*
 * cl_smooth.c -- smooth movement in a game on another computer
 *
 * Packets come late and in bunches, above all over Wi-Fi. The original draws
 * the newest one as soon as it is there: everything stops and jumps, and the
 * own steps only show after the way to the server and back. Here
 *
 *   - messages wait in a queue until the clock of the drawn world reaches them.
 *     That clock runs evenly, just so far behind the server's that nearly all
 *     packets are there in time (cl_smooth);
 *   - the player's own movement is worked out from the inputs that the server
 *     cannot have answered yet, with the server's rules (cl_predict). What it
 *     then says differently is blended in.
 *
 * Nothing of this runs in a local game or a demo.
 * cl_showsmooth 1 logs every picture, 2 shows the numbers on the screen.
 */
#include "quakedef.h"

#pragma GCC diagnostic error "-Wimplicit-function-declaration"

static cvar_t	cl_smooth = {"cl_smooth", "1"};
static cvar_t	cl_predict = {"cl_predict", "1"};
static cvar_t	cl_showsmooth = {"cl_showsmooth", "0"};

extern cvar_t	sv_friction, sv_edgefriction, sv_stopspeed, sv_maxspeed, sv_accelerate, sv_gravity;
int ClipVelocity (vec3_t in, vec3_t normal, vec3_t out, float overbounce);

#define MAX_DELAY		0.12f	// seconds; packets later than that are not waited for
#define SLEW			0.1f	// the clock runs at most this much faster or slower
#define MAX_PREDICT		0.35f	// seconds

//=============================================================================
// the queue

#define QUEUE_BYTES		(NET_MAXMESSAGE * 2)
#define QUEUE_MSGS		256

typedef struct
{
	int			start, len, ret;
	qboolean	timed;
} queued_t;

static byte		qdata[QUEUE_BYTES];
static queued_t	queue[QUEUE_MSGS];
static unsigned	qhead, qtail;		// count up for ever
static int		qend;				// where the next one goes
static qboolean	qdead;				// the connection ended behind them

// arrival minus the server's time, for the last packets
#define LATES	256
#define RARE	(LATES / 25)		// so many of them may come later than the delay
static float	offsets[LATES];
static unsigned	numoffsets;
static float	lastservertime, interval;
static float	base;				// the offset of the fastest packets
static float	delay;

static float	msg_base;			// base when the drawn message was taken

static void Clock_Reset (void)
{
	numoffsets = 0;
	lastservertime = 0;
	interval = 0.05f;
	base = delay = 0;
}

void CLS_Clear (void)
{
	qhead = qtail = 0;
	qend = 0;
	qdead = false;
	Clock_Reset ();
	CLP_Clear ();
}

static qboolean Remote (void)
{
	return cls.state == ca_connected && !sv.active && !cls.demoplayback && cls.netcon && cls.netcon->driver;
}

static void Clock_Arrived (float servertime)
{
	float	first = 1e9f, late[RARE + 1], l;
	int		i, j, n, rare;

	if (lastservertime && servertime > lastservertime && servertime - lastservertime < 0.25f)
		interval += (servertime - lastservertime - interval) * 0.05f;
	lastservertime = servertime;
	offsets[numoffsets++ % LATES] = realtime - servertime;

	n = numoffsets < LATES ? numoffsets : LATES;
	// the way got longer: the old fastest ones count for half as long
	for (i = 1; i <= n && i <= LATES / 2; i++)
		if (offsets[(numoffsets - i) % LATES] < first)
			first = offsets[(numoffsets - i) % LATES];
	// The latest few do not count. Waiting longer after a rare pause would
	// not have hidden it, and the next one is far away.
	rare = n / 25;
	for (i = 0; i <= rare; i++)
		late[i] = 0;
	for (i = 0; i < n; i++)
	{
		l = offsets[i] - first;
		if (l <= late[rare])
			continue;
		for (j = rare; j && late[j - 1] < l; j--)
			late[j] = late[j - 1];
		late[j] = l;
	}
	base = first;
	delay = late[rare] + interval;
	if (delay > MAX_DELAY)
		delay = MAX_DELAY;
}

static void Sum_Arrived (void);

static void Put (int ret)
{
	queued_t	*q = &queue[qhead % QUEUE_MSGS];
	float		t;

	if (qhead == qtail)
		qend = 0;
	q->start = qend;
	q->len = net_message.cursize;
	q->ret = ret;
	q->timed = q->len >= 5 && net_message.data[0] == svc_time;
	memcpy (qdata + qend, net_message.data, q->len);
	qend += q->len;
	qhead++;
	if (q->timed)
	{
		Sum_Arrived ();
		memcpy (&t, net_message.data + 1, 4);
		Clock_Arrived (LittleFloat (t));
	}
}

static int Take (void)
{
	queued_t	*q = &queue[qtail++ % QUEUE_MSGS];

	SZ_Clear (&net_message);
	SZ_Write (&net_message, qdata + q->start, q->len);
	return q->ret;
}

static qboolean Room (void)
{
	unsigned	i;
	int			first;

	if (qhead - qtail == QUEUE_MSGS)
		return false;
	if (qhead == qtail || qend + NET_MAXMESSAGE <= QUEUE_BYTES)
		return true;
	// to the front, where the ones taken were
	first = queue[qtail % QUEUE_MSGS].start;
	memmove (qdata, qdata + first, qend - first);
	for (i = qtail; i != qhead; i++)
		queue[i % QUEUE_MSGS].start -= first;
	qend -= first;
	return qend + NET_MAXMESSAGE <= QUEUE_BYTES;
}

// What has come goes into the queue, and the clock of the drawn world goes on.
// cl.time has already got this picture's time.
void CLS_Frame (void)
{
	int		r;
	float	e, m;

	if (!Remote () || cls.signon != SIGNONS || !cl_smooth.value)
	{
		if (qhead == qtail)
			Clock_Reset ();
		return;
	}
	while (!qdead && Room ())
	{
		r = NET_GetMessage (cls.netcon);
		if (r == -1)
			qdead = true;
		if (r != 1 && r != 2)
			break;
		if (net_message.cursize != 1 || net_message.data[0] != svc_nop)
			Put (r);
	}
	if (!numoffsets)
		return;
	e = realtime - base - delay - cl.time;
	m = SLEW * host_frametime;
	if (e < 0.25f && e > -0.25f)
	{
		if (e > m)
			e = m;
		else if (e < -m)
			e = -m;
	}
	cl.time += e;
	if (cl.time < cl.oldtime && e > -0.25f)
		cl.time = cl.oldtime;
}

// like NET_GetMessage
int CLS_GetMessage (void)
{
	qboolean	smooth = Remote () && cls.signon == SIGNONS && cl_smooth.value;

	if (qhead != qtail)
	{
		if (smooth && Room () && !qdead && queue[qtail % QUEUE_MSGS].timed && cl.time < cl.mtime[0])
			return 0;
		msg_base = base;
		return Take ();
	}
	if (qdead)
	{
		qdead = false;
		return -1;
	}
	return smooth ? 0 : NET_GetMessage (cls.netcon);
}

qboolean CLS_Active (void)
{
	return numoffsets && Remote () && cls.signon == SIGNONS && cl_smooth.value;
}

//=============================================================================
// the player's own movement, after sv_user.c and sv_phys.c

typedef struct
{
	vec3_t		org, vel;
	qboolean	onground, jumped;		// jumped: the button is still down
	int			water;
} pstate_t;

typedef struct
{
	float		time;
	vec3_t		angles;
	float		forward, side, up;
	qboolean	jump;
} pcmd_t;

#define CMDS	128
static pcmd_t	cmds[CMDS];
static unsigned	numcmds;

static pstate_t	pred;				// at pred_time
static float	pred_time;
static qboolean	pred_valid, pred_new;
static qboolean	msg_onground;
static vec3_t	pred_offset;		// still to be blended away
static float	pred_error;			// shown by cl_showsmooth

#define MAX_SOLIDS	32
static entity_t	*solids[MAX_SOLIDS];
static int		numsolids;

void CLP_Clear (void)
{
	numcmds = 0;
	pred_valid = pred_new = false;
}

// the server gets the angles in these steps
static float SentAngle (float a)
{
	if (cl.protocol == PROTOCOL_NETQUAKE)
		return ((int)(a * 256 / 360) & 255) * (360.0f / 256);
	return a;
}

void CLP_Command (usercmd_t *cmd, int buttons)
{
	pcmd_t	*c = &cmds[numcmds++ % CMDS];
	int		i;

	c->time = realtime;
	for (i = 0; i < 3; i++)
		c->angles[i] = SentAngle (cl.viewangles[i]);
	if (c->angles[PITCH] > 180)
		c->angles[PITCH] -= 360;
	c->forward = cmd->forwardmove;
	c->side = cmd->sidemove;
	c->up = cmd->upmove;
	c->jump = (buttons & 2) != 0;
}

// after each message from the server
void CLP_Message (void)
{
	msg_onground = cl.onground;
	pred_new = true;
}

static void FindSolids (vec3_t org)
{
	int			i, j;
	entity_t	*e;

	numsolids = 0;
	for (i = 1; i < cl.num_entities && numsolids < MAX_SOLIDS; i++)
	{
		e = &cl_entities[i];
		if (!e->model || e->model->name[0] != '*' || e->msgtime != cl.mtime[0])
			continue;
		for (j = 0; j < 3; j++)
			if (org[j] < e->msg_origins[0][j] + e->model->mins[j] - 200
				|| org[j] > e->msg_origins[0][j] + e->model->maxs[j] + 200)
				break;
		if (j == 3)
			solids[numsolids++] = e;
	}
}

static void TraceHull (hull_t *hull, vec3_t start, vec3_t end, trace_t *t)
{
	memset (t, 0, sizeof(*t));
	t->fraction = 1;
	t->allsolid = true;
	VectorCopy (end, t->endpos);
	SV_RecursiveHullCheck (hull, hull->firstclipnode, 0, 1, start, end, t);
}

static trace_t Trace (int hull, vec3_t start, vec3_t end)
{
	trace_t	best, t;
	vec3_t	s, e;
	float	*o;
	int		i;

	TraceHull (&cl.worldmodel->hulls[hull], start, end, &best);
	for (i = 0; i < numsolids; i++)
	{
		o = solids[i]->msg_origins[0];
		VectorSubtract (start, o, s);
		VectorSubtract (end, o, e);
		TraceHull (&solids[i]->model->hulls[hull], s, e, &t);
		if (t.allsolid || t.startsolid || t.fraction < best.fraction)
		{
			VectorAdd (t.endpos, o, t.endpos);
			if (best.startsolid)
				t.startsolid = true;
			best = t;
		}
	}
	return best;
}

static int Contents (vec3_t org, float z)
{
	vec3_t	p;

	VectorCopy (org, p);
	p[2] += z;
	return SV_HullPointContents (&cl.worldmodel->hulls[0], cl.worldmodel->hulls[0].firstclipnode, p);
}

static int WaterLevel (vec3_t org)
{
	if (Contents (org, -23) > CONTENTS_WATER || Contents (org, -23) < CONTENTS_LAVA)
		return 0;
	if (Contents (org, 4) > CONTENTS_WATER || Contents (org, 4) < CONTENTS_LAVA)
		return 1;
	if (Contents (org, DEFAULT_VIEWHEIGHT) > CONTENTS_WATER || Contents (org, DEFAULT_VIEWHEIGHT) < CONTENTS_LAVA)
		return 2;
	return 3;
}

static int FlyMove (pstate_t *p, float time, vec3_t wall)
{
	vec3_t	planes[5], primal, original, new, end, dir;
	trace_t	t;
	float	left = time, d;
	int		bump, i, j, n = 0, blocked = 0;

	VectorCopy (p->vel, original);
	VectorCopy (p->vel, primal);
	for (bump = 0; bump < 4; bump++)
	{
		if (!p->vel[0] && !p->vel[1] && !p->vel[2])
			break;
		VectorMA (p->org, left, p->vel, end);
		t = Trace (1, p->org, end);
		if (t.allsolid)
		{
			VectorCopy (vec3_origin, p->vel);
			return 3;
		}
		if (t.fraction > 0)
		{
			VectorCopy (t.endpos, p->org);
			VectorCopy (p->vel, original);
			n = 0;
		}
		if (t.fraction == 1)
			break;
		if (t.plane.normal[2] > 0.7f)
		{
			blocked |= 1;
			p->onground = true;
		}
		if (!t.plane.normal[2])
		{
			blocked |= 2;
			VectorCopy (t.plane.normal, wall);
		}
		left -= left * t.fraction;
		if (n >= 5)
		{
			VectorCopy (vec3_origin, p->vel);
			return 3;
		}
		VectorCopy (t.plane.normal, planes[n]);
		n++;
		for (i = 0; i < n; i++)
		{
			ClipVelocity (original, planes[i], new, 1);
			for (j = 0; j < n; j++)
				if (j != i && DotProduct (new, planes[j]) < 0)
					break;
			if (j == n)
				break;
		}
		if (i != n)
		{
			VectorCopy (new, p->vel);
		}
		else
		{
			if (n != 2)
			{
				VectorCopy (vec3_origin, p->vel);
				return 7;
			}
			CrossProduct (planes[0], planes[1], dir);
			d = DotProduct (dir, p->vel);
			VectorScale (dir, d, p->vel);
		}
		if (DotProduct (p->vel, primal) <= 0)
		{
			VectorCopy (vec3_origin, p->vel);
			return blocked;
		}
	}
	return blocked;
}

static void WalkMove (pstate_t *p, pcmd_t *c, float time)
{
	pstate_t	old = *p, flat;
	vec3_t		end, wall, forward, right, up, into;
	trace_t		t;
	qboolean	wasonground = p->onground;
	int			clip, i;
	float		d;

	p->onground = false;
	clip = FlyMove (p, time, wall);
	if (!(clip & 2) || (!wasonground && !p->water))
		return;
	flat = *p;

	// up, forward and down again
	VectorCopy (old.org, p->org);
	VectorCopy (p->org, end);
	end[2] += 18;
	t = Trace (1, p->org, end);
	VectorCopy (t.endpos, p->org);
	p->vel[0] = old.vel[0];
	p->vel[1] = old.vel[1];
	p->vel[2] = 0;
	clip = FlyMove (p, time, wall);
	if (clip & 2)
	{	// extra friction when facing a wall
		AngleVectors (c->angles, forward, right, up);
		d = DotProduct (wall, forward) + 0.5f;
		if (d < 0)
		{
			VectorScale (wall, DotProduct (wall, p->vel), into);
			for (i = 0; i < 2; i++)
				p->vel[i] = (p->vel[i] - into[i]) * (1 + d);
		}
	}
	VectorCopy (p->org, end);
	end[2] += -18 + old.vel[2] * time;
	t = Trace (1, p->org, end);
	VectorCopy (t.endpos, p->org);
	if (t.fraction < 1 && t.plane.normal[2] > 0.7f)
		p->onground = true;
	else
		*p = flat;
}

static void Accelerate (pstate_t *p, vec3_t dir, float limit, float speed, float time)
{
	float	add = limit - DotProduct (p->vel, dir), a = sv_accelerate.value * time * speed;

	if (add <= 0)
		return;
	if (a > add)
		a = add;
	VectorMA (p->vel, a, dir, p->vel);
}

static void Step (pstate_t *p, pcmd_t *c, float time)
{
	vec3_t	angles, forward, right, up, wish, start, stop;
	float	speed, wishspeed, control, new, f;
	int		i;

	// SV_ClientThink
	VectorCopy (c->angles, angles);
	if (p->water < 2)
		angles[PITCH] = -angles[PITCH] / 3;
	angles[ROLL] = 0;
	AngleVectors (angles, forward, right, up);
	for (i = 0; i < 3; i++)
		wish[i] = forward[i] * c->forward + right[i] * c->side;

	if (p->water >= 2)
	{
		if (!c->forward && !c->side && !c->up)
			wish[2] -= 60;
		else
			wish[2] += c->up;
		wishspeed = VectorNormalize (wish);
		if (wishspeed > sv_maxspeed.value)
			wishspeed = sv_maxspeed.value;
		wishspeed *= 0.7f;
		speed = Length (p->vel);
		new = speed - time * speed * sv_friction.value;
		if (new < 0)
			new = 0;
		if (speed)
			VectorScale (p->vel, new / speed, p->vel);
		if (wishspeed > new)
		{
			f = sv_accelerate.value * wishspeed * time;
			if (f > wishspeed - new)
				f = wishspeed - new;
			VectorMA (p->vel, f, wish, p->vel);
		}
	}
	else
	{
		wish[2] = 0;
		wishspeed = VectorNormalize (wish);
		if (wishspeed > sv_maxspeed.value)
			wishspeed = sv_maxspeed.value;
		if (p->onground)
		{
			speed = sqrtf (p->vel[0] * p->vel[0] + p->vel[1] * p->vel[1]);
			if (speed)
			{
				start[0] = stop[0] = p->org[0] + p->vel[0] / speed * 16;
				start[1] = stop[1] = p->org[1] + p->vel[1] / speed * 16;
				start[2] = p->org[2] - 24;
				stop[2] = start[2] - 34;
				f = sv_friction.value;
				if (Trace (0, start, stop).fraction == 1)
					f *= sv_edgefriction.value;
				control = speed < sv_stopspeed.value ? sv_stopspeed.value : speed;
				new = speed - time * control * f;
				if (new < 0)
					new = 0;
				VectorScale (p->vel, new / speed, p->vel);
			}
			Accelerate (p, wish, wishspeed, wishspeed, time);
		}
		else
			Accelerate (p, wish, wishspeed > 30 ? 30 : wishspeed, wishspeed, time);
	}

	// PlayerPreThink of the game's rules
	if (!c->jump)
		p->jumped = false;
	else if (p->water >= 2)
		p->vel[2] = 100;
	else if (p->onground && !p->jumped)
	{
		p->jumped = true;
		p->onground = false;
		p->vel[2] += 270;
	}

	// SV_Physics_Client
	p->water = WaterLevel (p->org);
	if (p->water < 2)
		p->vel[2] -= sv_gravity.value * time;
	WalkMove (p, c, time);
}

// the inputs from one moment to another
static void Run (pstate_t *p, float from, float to)
{
	unsigned	i, first = numcmds > CMDS - 1 ? numcmds - (CMDS - 1) : 0;
	float		end, dt;
	pcmd_t		*c;

	if (first == numcmds)
		return;
	for (i = numcmds - 1; i > first && cmds[i % CMDS].time > from; i--)
		;
	for (; i != numcmds && from < to; i++)
	{
		c = &cmds[i % CMDS];
		end = i + 1 == numcmds ? to : cmds[(i + 1) % CMDS].time;
		if (end > to)
			end = to;
		while (end - from > 0.0005f)
		{
			dt = end - from;
			if (dt > 0.034f)
				dt = 0.034f;
			else if (dt > 0.02f)
				dt *= 0.5f;
			Step (p, c, dt);
			from += dt;
		}
		if (end > from)
			from = end;
	}
}

// Positions come rounded to 1/8, which can put them just inside a floor or wall.
static qboolean Free (vec3_t org)
{
	static const float	nudge[3] = {0, 0.125f, -0.125f};
	vec3_t	p;
	trace_t	t;
	int		x, y, z;

	for (z = 0; z < 3; z++)
		for (x = 0; x < 3; x++)
			for (y = 0; y < 3; y++)
			{
				p[0] = org[0] + nudge[x];
				p[1] = org[1] + nudge[y];
				p[2] = org[2] + nudge[z];
				t = Trace (1, p, p);
				if (!t.startsolid && !t.allsolid)
				{
					VectorCopy (p, org);
					return true;
				}
			}
	return false;
}

// After the entities were moved: the own one goes where the inputs lead.
void CLP_Move (void)
{
	entity_t	*ent = &cl_entities[cl.viewentity];
	pstate_t	p;
	vec3_t		err, to;
	trace_t		t;
	float		from, f, now = realtime;
	unsigned	i;

	if (!cl_predict.value || !CLS_Active () || cl.intermission || cl.paused || cl.stats[STAT_HEALTH] <= 0
		|| !cl.worldmodel || !ent->model || !cls.netcon->rtt || !numcmds)
	{
		pred_valid = false;
		return;
	}

	if (pred_valid)
	{
		FindSolids (pred.org);
		Run (&pred, pred_time, now);
	}
	if (pred_new || !pred_valid)
	{
		VectorCopy (ent->msg_origins[0], p.org);
		VectorCopy (cl.mvelocity[0], p.vel);
		p.onground = msg_onground;
		FindSolids (p.org);
		if (!Free (p.org))
		{	// in something that moves
			pred_valid = false;
			return;
		}
		p.water = WaterLevel (p.org);
		from = cl.mtime[0] + msg_base - cls.netcon->rtt;
		if (from < now - MAX_PREDICT)
			from = now - MAX_PREDICT;
		p.jumped = false;
		for (i = numcmds; i && i + CMDS > numcmds; i--)
			if (cmds[(i - 1) % CMDS].time <= from)
			{
				p.jumped = cmds[(i - 1) % CMDS].jump;
				break;
			}
		// The server's moment is only known to some milliseconds. Still on the
		// ground just after a press: the jump is yet to come.
		for (; p.jumped && p.onground && i > 1 && i + CMDS > numcmds; i--)
		{
			if (cmds[(i - 1) % CMDS].time < from - 0.05f)
				break;
			if (!cmds[(i - 2) % CMDS].jump)
				p.jumped = false;
		}
		Run (&p, from, now);
		if (pred_valid)
		{
			VectorSubtract (pred.org, p.org, err);
			pred_error = Length (err);
			if (pred_error > 64)
			{	// teleported
				VectorCopy (vec3_origin, pred_offset);
			}
			else
			{
				VectorAdd (pred_offset, err, pred_offset);
			}
		}
		else
		{
			VectorCopy (vec3_origin, pred_offset);
		}
		pred = p;
		pred_new = false;
		pred_valid = true;
	}
	pred_time = now;

	f = 1 - host_frametime * 10;
	if (f < 0)
		f = 0;
	VectorScale (pred_offset, f, pred_offset);
	VectorAdd (pred.org, pred_offset, to);
	t = Trace (1, pred.org, to);
	VectorCopy (t.endpos, ent->origin);
	VectorCopy (pred.vel, cl.velocity);
	cl.onground = pred.onground;
}

// of the last seconds, for the screen
static struct
{
	float	since, frame, gap, error;		// the longest or largest
	int		frames, stopped;
} sum;
static float	arrived_at;
static char		sum_text[2][48];

static void Sum_Arrived (void)
{
	if (arrived_at && realtime - arrived_at > sum.gap)
		sum.gap = realtime - arrived_at;
	arrived_at = realtime;
}

void CLS_Show (void)
{
	if (!cl_showsmooth.value || !Remote () || cls.signon != SIGNONS)
	{
		sum_text[0][0] = sum_text[1][0] = 0;
		return;
	}
	if (cl_showsmooth.value == 1)
	{
		Sys_Printf ("SMOOTH%d %.4f time %.4f new %.4f delay %.4f gap %.4f rtt %.4f err %.2f wait %u org %.2f %.2f %.2f\n",
			pred_valid, realtime, cl.time, cl.mtime[0], delay, interval, cls.netcon->rtt, pred_error, qhead - qtail,
			cl_entities[cl.viewentity].origin[0], cl_entities[cl.viewentity].origin[1], cl_entities[cl.viewentity].origin[2]);
		return;
	}
	sum.frames++;
	if (cl.time > cl.mtime[0])
		sum.stopped++;
	if (host_frametime > sum.frame)
		sum.frame = host_frametime;
	if (pred_valid && pred_error > sum.error)
		sum.error = pred_error;
	if (realtime - sum.since < 3)
		return;
	if (sum.since && sum.frames > 1)
	{
		sprintf (sum_text[0], "fps %d worst %d ms  delay %d  rtt %d", (int)(sum.frames / (realtime - sum.since) + 0.5f),
			(int)(sum.frame * 1000), (int)(delay * 1000), (int)(cls.netcon->rtt * 1000));
		sprintf (sum_text[1], "gap %d ms  still %d%%  jump %d", (int)(sum.gap * 1000), sum.stopped * 100 / sum.frames, (int)sum.error);
	}
	memset (&sum, 0, sizeof(sum));
	sum.since = realtime;
}

void CLS_Draw (void)
{
	if (cl_showsmooth.value != 2 || !sum_text[0][0])
		return;
	Draw_String (scr_vrect.x + 8, scr_vrect.y + 24, sum_text[0]);
	Draw_String (scr_vrect.x + 8, scr_vrect.y + 32, sum_text[1]);
}

void CLS_Init (void)
{
	Cvar_RegisterVariable (&cl_smooth);
	Cvar_RegisterVariable (&cl_predict);
	Cvar_RegisterVariable (&cl_showsmooth);
	Clock_Reset ();
}
