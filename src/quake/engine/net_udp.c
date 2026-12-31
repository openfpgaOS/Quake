/*
 * net_udp.c -- UDP for Quake's network protocol, over Wi-Fi: the OS moves the
 * packets through a ChisLink on the link port (of_udp.h).
 *
 * The OS has two sockets, Quake wants one for searching, one for new players
 * and one for each player. So all players of a game on this console share the
 * server's port, and their packets are told apart by the sender's address:
 *
 *   SOCK_SEARCH     asks for servers; opened when needed
 *   SOCK_GAME       this console as a player on another server
 *   SOCK_SERVER     the server's port: requests of new players
 *   SOCK_PLAYER..   the server's port: packets of one player each
 *
 * Nothing here turns the Wi-Fi on before a menu or a command asks for it.
 */
#include "quakedef.h"
#include "net_udp.h"

#include <stdlib.h>
#include <string.h>

#include "of_udp.h"

extern int		m_state, m_return_state;
extern qboolean	m_return_onerror;
extern char		m_return_reason[32];

enum { SOCK_SEARCH, SOCK_GAME, SOCK_SERVER, SOCK_PLAYER, SOCKS = SOCK_PLAYER + MAX_SCOREBOARD };

#define ADDR_INET		2
#define RETRY_AFTER		5		// seconds; opening can take time, and the game stands still
#define DEAD_AFTER		45		// seconds of silence after the ChisLink was lost
#define WIFI_WAIT		60		// the OS may have to let go of a controller first
#define ADAPTER_WAIT	20		// a ChisLink that was just switched on

typedef struct
{
	qboolean			open;
	int					os;				// socket of the OS, 0 if none (yet)
	int					port;			// SOCK_GAME
	unsigned			losses;			// of the ChisLink, when it was opened
	float				heard;			// or opened, or tried to
	struct qsockaddr	peer;			// SOCK_PLAYER
} sock_t;

static sock_t	socks[SOCKS];

// packets on the server's port that somebody else has to read
#define QUEUE	16
static struct
{
	int					sock;			// 0 is free: nothing for SOCK_SEARCH comes here
	unsigned			order;
	int					len;
	struct qsockaddr	from;
	byte				data[OF_UDP_MAX];
} queue[QUEUE];
static unsigned	queue_order;

static unsigned	packets_out, packets_in;

// Servers outside of the ChisLink's own network do not hear a search. These are
// asked by name or number, "address" or "address:port".
#define ADDRESSES	4
static cvar_t	net_server[ADDRESSES] =
{
	{"net_server1", "", true}, {"net_server2", "", true},
	{"net_server3", "", true}, {"net_server4", "", true}
};

//=============================================================================

static void MakeAddr (struct qsockaddr *a, unsigned ip, int port)
{
	memset (a, 0, sizeof(*a));
	a->sa_family = ADDR_INET;
	a->sa_data[0] = port >> 8;
	a->sa_data[1] = port;
	a->sa_data[2] = ip >> 24;
	a->sa_data[3] = ip >> 16;
	a->sa_data[4] = ip >> 8;
	a->sa_data[5] = ip;
}

static unsigned AddrIP (struct qsockaddr *a)
{
	return (unsigned)a->sa_data[2] << 24 | a->sa_data[3] << 16 | a->sa_data[4] << 8 | a->sa_data[5];
}

int UDP_GetSocketPort (struct qsockaddr *addr)
{
	return addr->sa_data[0] << 8 | addr->sa_data[1];
}

int UDP_SetSocketPort (struct qsockaddr *addr, int port)
{
	addr->sa_data[0] = port >> 8;
	addr->sa_data[1] = port;
	return 0;
}

char *UDP_AddrToString (struct qsockaddr *addr)
{
	static char	s[24];

	snprintf (s, sizeof(s), "%u.%u.%u.%u:%u", addr->sa_data[2], addr->sa_data[3],
		addr->sa_data[4], addr->sa_data[5], (unsigned)UDP_GetSocketPort (addr));
	return s;
}

// 0: the same, 1: another port of the same computer, -1: another one
int UDP_AddrCompare (struct qsockaddr *a, struct qsockaddr *b)
{
	if (a->sa_family != b->sa_family || AddrIP (a) != AddrIP (b))
		return -1;
	return UDP_GetSocketPort (a) != UDP_GetSocketPort (b);
}

// "1.2.3.4" or "1.2.3.4:26000"
int UDP_StringToAddr (char *s, struct qsockaddr *addr)
{
	unsigned	n[5] = {0, 0, 0, 0, 0};
	int			i;

	for (i = 0; i < 5; i++)
	{
		if (*s < '0' || *s > '9')
			return -1;
		while (*s >= '0' && *s <= '9')
		{
			n[i] = n[i] * 10 + *s++ - '0';
			if (n[i] > (i < 4 ? 255 : 65535))
				return -1;
		}
		if (i == 3 && !*s)
		{
			n[4] = net_hostport;
			break;
		}
		if (i < 4 && *s++ != (i < 3 ? '.' : ':'))
			return -1;
	}
	if (*s)
		return -1;
	MakeAddr (addr, n[0] << 24 | n[1] << 16 | n[2] << 8 | n[3], n[4]);
	return 0;
}

int UDP_GetNameFromAddr (struct qsockaddr *addr, char *name)
{
	Q_strcpy (name, UDP_AddrToString (addr));
	return 0;
}

// Numbers never wait, a name up to five seconds.
int UDP_GetAddrFromName (char *name, struct qsockaddr *addr)
{
	char		host[NET_NAMELEN], *colon;
	uint32_t	ip;
	int			port = net_hostport;

	if (!UDP_StringToAddr (name, addr))
		return 0;

	snprintf (host, sizeof(host), "%s", name);
	colon = strchr (host, ':');
	if (colon)
	{
		*colon = 0;
		port = Q_atoi (colon + 1);
	}
	if (!host[0] || port < 1 || port > 65535 || !UDP_Wifi () || of_resolve (host, &ip) < 0)
		return -1;
	MakeAddr (addr, ip, port);
	return 0;
}

//=============================================================================

static unsigned Losses (void)
{
	of_wifi_info_t	w;

	of_wifi (0, &w);
	return w.losses;
}

static void CloseOS (sock_t *s);

// What the player chose, for the messages.
static struct { char *missing, *failed, *waiting, *looking; } links[3] =
{
	{"No ChisLink on the link port", "No Wi-Fi", "Joining the Wi-Fi", "Looking for the ChisLink"},
	{"No link cable found", "The other Pocket is silent", "Connecting", "Looking for the other Pocket"},
	{"No wireless adapter found", "Wireless does not connect", "Looking for other Pockets", "Looking for the adapter"}
};
static int	net_link;

void UDP_Choose (int link)
{
	int		i;

	if (link != OF_NET_CHISLINK + net_link)
		for (i = 0; i < SOCKS; i++)
		{	// opened again on the other network when they are needed
			CloseOS (&socks[i]);
			socks[i].heard = 0;
		}
	net_link = link - OF_NET_CHISLINK;
	of_wifi (link, NULL);
}

qboolean UDP_Wifi (void)
{
	return of_wifi (1, NULL) == OF_WIFI_ON;
}

qboolean UDP_WaitForWifi (void)
{
	of_wifi_info_t	w;
	float			start = Sys_FloatTime (), seen = start, now;
	char			*problem;

	if (!tcpipAvailable || UDP_Wifi ())
		return true;		// without a link port there may be other drivers

	Con_Printf ("Waiting for the network...\n");
	SCR_UpdateScreen ();
	for (;;)
	{
		now = Sys_FloatTime ();
		of_wifi (1, &w);
		if (w.state == OF_WIFI_ON)
			return true;
		if (w.state != OF_WIFI_NO_ADAPTER)
			seen = now;
		if (w.state == OF_WIFI_UNSUPPORTED)
			problem = "This core cannot do that";
		else if (now - seen > ADAPTER_WAIT)
			problem = links[net_link].missing;
		else if (now - start > WIFI_WAIT)
			problem = links[net_link].failed;
		else
			continue;
		Con_Printf ("%s\n", problem);
		snprintf (m_return_reason, sizeof(m_return_reason), "%s", problem);
		if (m_return_onerror)
		{	// the menu shows the reason
			key_dest = key_menu;
			m_state = m_return_state;
			m_return_onerror = false;
		}
		return false;
	}
}

void UDP_Status (char lines[2][40])
{
	char			*states[4] = {links[net_link].looking, "Wi-Fi is off", links[net_link].waiting, ""};
	of_wifi_info_t	w;

	of_wifi (0, &w);
	lines[0][0] = lines[1][0] = 0;
	if (w.state < 0)
		return;
	if (w.state == OF_WIFI_ON)
		snprintf (lines[0], 40, "%u.%u.%u.%u sent %u heard %u", (unsigned)(w.ip >> 24),
			(unsigned)(w.ip >> 16) & 255, (unsigned)(w.ip >> 8) & 255, (unsigned)w.ip & 255,
			packets_out, packets_in);
	else if (w.error)
		snprintf (lines[0], 40, "%s, error %u", states[w.state & 3], (unsigned)w.error);
	else
		snprintf (lines[0], 40, "%s", states[w.state & 3]);
	if (net_link == 0)
		snprintf (lines[1], 40, "controller %s", w.pad & 1 ? "on" : "off");
}

//=============================================================================

static void CloseOS (sock_t *s)
{
	if (s->os)
		of_udp_close (s->os);
	s->os = 0;
}

static qboolean OpenOS (sock_t *s, int port)
{
	int		n;

	n = of_udp_open (port);
	s->os = n > 0 ? n : 0;
	s->losses = Losses ();
	s->heard = Sys_FloatTime ();
	return s->os != 0;
}

// The two sockets that are opened when they are needed, and again after the
// ChisLink restarted.
static qboolean Ready (int sock)
{
	sock_t	*s = &socks[sock];

	if (!s->open || of_wifi (0, NULL) != OF_WIFI_ON)
		return false;
	if (s->os && s->losses != Losses ())
	{
		CloseOS (s);
		s->heard = 0;
	}
	if (!s->os && s->heard && Sys_FloatTime () - s->heard < RETRY_AFTER)
		return false;
	return s->os || OpenOS (s, sock == SOCK_SERVER ? net_hostport : 0);
}

int UDP_Init (void)
{
	int		i;

	for (i = 0; i < ADDRESSES; i++)
		Cvar_RegisterVariable (&net_server[i]);

	if (of_wifi (0, NULL) == OF_WIFI_UNSUPPORTED)
		return -1;
	tcpipAvailable = true;
	socks[SOCK_SEARCH].open = true;
	return SOCK_SEARCH;
}

void UDP_Shutdown (void)
{
	int		i;

	for (i = 0; i < SOCKS; i++)
	{
		CloseOS (&socks[i]);
		socks[i].open = false;
	}
	tcpipAvailable = false;
}

static void Forget (int sock)
{
	int		i;

	for (i = 0; i < QUEUE; i++)
		if (queue[i].sock == sock)
			queue[i].sock = 0;
}

void UDP_Listen (qboolean state)
{
	if (state)
		UDP_Wifi ();	// the game starts at once, others can join when it is on
	else
	{
		CloseOS (&socks[SOCK_SERVER]);
		Forget (SOCK_SERVER);
	}
	socks[SOCK_SERVER].open = state;
	socks[SOCK_SERVER].heard = 0;
}

// The server's port is for a new player here, all others are for a game elsewhere.
int UDP_OpenSocket (int port)
{
	int		i;

	if (port && port == net_hostport)
	{
		for (i = SOCK_PLAYER; i < SOCKS; i++)
			if (!socks[i].open)
			{
				socks[i].open = true;
				return i;
			}
		return -1;
	}

	if (socks[SOCK_GAME].open || !UDP_Wifi ())
		return -1;
	// A number of our own, to have the same one again after the ChisLink was
	// unplugged: the server knows its players by it.
	if (!port)
		port = 40000 + ((int)(Sys_FloatTime () * 1000) & 8191);
	socks[SOCK_GAME].port = port;
	if (!OpenOS (&socks[SOCK_GAME], port))
	{	// the OS has two: search again later
		CloseOS (&socks[SOCK_SEARCH]);
		socks[SOCK_SEARCH].heard = 0;
		if (!OpenOS (&socks[SOCK_GAME], port))
			return -1;
	}
	socks[SOCK_GAME].open = true;
	return SOCK_GAME;
}

int UDP_CloseSocket (int sock)
{
	CloseOS (&socks[sock]);
	if (sock >= SOCK_PLAYER)
		Forget (sock);
	socks[sock].open = false;
	return 0;
}

int UDP_Connect (int sock, struct qsockaddr *addr)
{
	socks[sock].peer = *addr;
	return 0;
}

int UDP_GetSocketAddr (int sock, struct qsockaddr *addr)
{
	of_wifi_info_t	w;

	of_wifi (0, &w);
	MakeAddr (addr, w.ip, sock >= SOCK_SERVER ? net_hostport : 0);
	return 0;
}

//=============================================================================

static int Receive (int sock, byte *buf, int len, struct qsockaddr *addr)
{
	uint32_t	ip;
	uint16_t	port;
	int			n;

	n = of_udp_recv (socks[sock].os, &ip, &port, buf, len);
	if (n > 0)
	{
		packets_in++;
		socks[sock].heard = Sys_FloatTime ();
		MakeAddr (addr, ip, port);
	}
	return n;
}

// Everything that waits on the server's port into the queue. If that is full,
// the OS keeps the rest.
static void Sort (void)
{
	int		i, k, n;

	if (!Ready (SOCK_SERVER))
		return;
	for (i = 0; i < QUEUE; i++)
	{
		while (!queue[i].sock)
		{
			n = Receive (SOCK_SERVER, queue[i].data, OF_UDP_MAX, &queue[i].from);
			if (n <= 0)
				return;
			if (n < 4)
				continue;
			if (queue[i].data[0] & (NETFLAG_CTL >> 24))
				k = SOCK_SERVER;
			else
			{
				for (k = SOCK_PLAYER; k < SOCKS; k++)
					if (socks[k].open && !UDP_AddrCompare (&socks[k].peer, &queue[i].from))
						break;
				if (k == SOCKS)
					continue;
			}
			queue[i].len = n;
			queue[i].order = queue_order++;
			queue[i].sock = k;
		}
	}
}

static int Oldest (int sock)
{
	int		i, k = -1;

	for (i = 0; i < QUEUE; i++)
		if (queue[i].sock == sock && (k < 0 || (int)(queue[i].order - queue[k].order) < 0))
			k = i;
	return k;
}

int UDP_CheckNewConnections (void)
{
	if (!socks[SOCK_SERVER].open)
		return -1;
	Sort ();
	return Oldest (SOCK_SERVER) < 0 ? -1 : SOCK_SERVER;
}

int UDP_Read (int sock, byte *buf, int len, struct qsockaddr *addr)
{
	static float	lost, tried;
	sock_t	*s = &socks[sock];
	int		i, n;

	if (sock >= SOCK_SERVER)
	{
		i = Oldest (sock);
		if (i < 0)
		{
			Sort ();
			i = Oldest (sock);
			if (i < 0)
				return 0;
		}
		n = queue[i].len < len ? queue[i].len : len;
		memcpy (buf, queue[i].data, n);
		*addr = queue[i].from;
		queue[i].sock = 0;
		return n;
	}

	if (sock == SOCK_SEARCH)
	{
		if (!Ready (sock))
			return 0;
		n = Receive (sock, buf, len, addr);
		return n > 0 ? n : 0;
	}

	n = Receive (sock, buf, len, addr);
	if (n > 0)
		return n;
	// A ChisLink that restarted has forgotten the socket.
	if (s->losses != Losses ())
	{
		if (!lost)
			lost = Sys_FloatTime ();
		if (Sys_FloatTime () - s->heard > DEAD_AFTER && Sys_FloatTime () - lost > DEAD_AFTER)
			return -1;
		if (of_wifi (0, NULL) == OF_WIFI_ON && Sys_FloatTime () - tried > RETRY_AFTER)
		{
			tried = Sys_FloatTime ();
			CloseOS (s);
			if (OpenOS (s, s->port))
				lost = 0;
			else
				s->losses--;	// not yet
		}
	}
	else
		lost = 0;
	return 0;
}

// What does not fit is lost, as on any network.
int UDP_Write (int sock, byte *buf, int len, struct qsockaddr *addr)
{
	int		os = socks[sock < SOCK_SERVER ? sock : SOCK_SERVER].os;

	if (os && of_udp_send (os, AddrIP (addr), UDP_GetSocketPort (addr), buf, len) > 0)
		packets_out++;
	return len;
}

int UDP_Broadcast (int sock, byte *buf, int len)
{
	static struct
	{
		char				name[NET_NAMELEN];
		qboolean			known;
		struct qsockaddr	addr;
	} asked[ADDRESSES];
	struct qsockaddr	addr;
	int					i;

	if (!Ready (sock))
		return 0;
	MakeAddr (&addr, 0xffffffffu, net_hostport);
	UDP_Write (sock, buf, len, &addr);

	for (i = 0; i < ADDRESSES; i++)
	{
		if (!net_server[i].string[0])
			continue;
		if (!asked[i].known || strncmp (asked[i].name, net_server[i].string, NET_NAMELEN - 1))
		{	// a name that nobody knows is not looked up in every search
			snprintf (asked[i].name, NET_NAMELEN, "%s", net_server[i].string);
			asked[i].known = true;
			if (UDP_GetAddrFromName (asked[i].name, &asked[i].addr))
				asked[i].addr.sa_family = 0;
		}
		if (asked[i].addr.sa_family)
			UDP_Write (sock, buf, len, &asked[i].addr);
	}
	return len;
}
