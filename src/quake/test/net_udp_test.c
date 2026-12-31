/*
 * net_udp_test.c -- engine/net_udp.c against a pretend OS: the Wi-Fi comes and
 * goes, two sockets for all, players that share a port.
 *
 *   make -C src/quake test-net
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static float now = 1;
static int state, joins_at = 1 << 30, asked, opens, updates;
static unsigned losses;
static struct { int open, port; } os[3];
static struct { int sock; unsigned ip; int port, len; unsigned char data[1500]; } in[64], out;
static int n_in, n_out;

#define OF_UDP_H
#define OF_UDP_MAX 1400
enum { OF_WIFI_UNSUPPORTED = -1, OF_WIFI_NO_ADAPTER, OF_WIFI_OFF, OF_WIFI_JOINING, OF_WIFI_ON };
typedef struct { int state; unsigned ip, gateway, error, losses, pad, slips, odd, lost; } of_wifi_info_t;
static int of_wifi (int want, of_wifi_info_t *o)
{
	asked |= want;
	now += 0.001f;		// so that waiting ends
	if (want && state == OF_WIFI_OFF) state = OF_WIFI_JOINING;
	if (state == OF_WIFI_JOINING && now >= joins_at) state = OF_WIFI_ON;
	if (o) *o = (of_wifi_info_t){ .state = state, .ip = state == OF_WIFI_ON ? 0xc0a80105 : 0, .losses = losses };
	return state;
}
static int of_udp_open (int port)
{
	int s = !os[1].open ? 1 : !os[2].open ? 2 : -1;
	opens++;
	if (state != OF_WIFI_ON || s < 0) return -1;
	os[s].open = 1; os[s].port = port;
	return s;
}
static void of_udp_close (int s) { assert (os[s].open); os[s].open = 0; }
static int of_udp_send (int s, unsigned ip, int port, void *d, int len)
{
	if (!os[s].open || len > OF_UDP_MAX) return -1;
	n_out++; out.sock = s; out.ip = ip; out.port = port; out.len = len; memcpy (out.data, d, len);
	return len;
}
static int of_udp_recv (int s, uint32_t *ip, uint16_t *port, void *d, int size)
{
	if (!os[s].open) return -1;
	for (int i = 0; i < n_in; i++)
		if (in[i].sock == s)
		{
			int len = in[i].len < size ? in[i].len : size;
			*ip = in[i].ip; *port = in[i].port; memcpy (d, in[i].data, len);
			memmove (in + i, in + i + 1, sizeof(in[0]) * (--n_in - i));
			return len;
		}
	return 0;
}
static int of_resolve (const char *n, uint32_t *ip) { if (strcmp (n, "quake.example")) return -1; *ip = 0x01020304; return 0; }

static void arrive (int s, unsigned ip, int port, int first, int mark)
{
	in[n_in].sock = s; in[n_in].ip = ip; in[n_in].port = port; in[n_in].len = 12;
	memset (in[n_in].data, mark, 12); in[n_in++].data[0] = first;
}

#include "../engine/net_udp.c"

// the engine
qboolean tcpipAvailable, m_return_onerror;
int net_hostport = 26000, m_state, m_return_state;
keydest_t key_dest;
char m_return_reason[32];
float Sys_FloatTime (void) { return now; }
void Con_Printf (char *f, ...) { }
void SCR_UpdateScreen (void) { updates++; }
void Cvar_RegisterVariable (cvar_t *v) { }
int Q_atoi (char *s) { return atoi (s); }
void Q_strcpy (char *d, char *s) { strcpy (d, s); }

int main (void)
{
	struct qsockaddr a, b, from;
	byte buf[1500];
	char line[2][40];
	int s, p, q, i;

	// Addresses.
	assert (!UDP_StringToAddr ("10.0.0.1:27911", &a) && !strcmp (UDP_AddrToString (&a), "10.0.0.1:27911"));
	assert (!UDP_StringToAddr ("10.0.0.1", &b) && UDP_GetSocketPort (&b) == 26000 && UDP_AddrCompare (&a, &b) == 1);
	UDP_SetSocketPort (&b, 27911); assert (!UDP_AddrCompare (&a, &b));
	assert (UDP_StringToAddr ("1.2.3.256", &a) && UDP_StringToAddr ("1.2.3", &a) && UDP_StringToAddr ("1.2.3.4x", &a)
		&& UDP_StringToAddr ("1.2.3.4:70000", &a) && UDP_StringToAddr ("", &a) && UDP_StringToAddr ("1.2.3.4:1x", &a) && UDP_StringToAddr ("1.2.3.4:", &a));

	// An old OS or a core without a link port: as before.
	state = OF_WIFI_UNSUPPORTED; assert (UDP_Init () == -1 && !tcpipAvailable && UDP_WaitForWifi ());

	// Nobody asks for the Wi-Fi at the start.
	state = OF_WIFI_OFF; assert (UDP_Init () == SOCK_SEARCH && tcpipAvailable && !asked && !opens);
	assert (!UDP_Broadcast (SOCK_SEARCH, buf, 4) && !n_out && !UDP_Read (SOCK_SEARCH, buf, 99, &from) && !asked);

	// No ChisLink, no Wi-Fi: both end, and the menu says why.
	state = OF_WIFI_NO_ADAPTER; m_return_onerror = true; m_return_state = 7; i = now;
	assert (!UDP_WaitForWifi () && now - i < 22 && strstr (m_return_reason, "ChisLink") && m_state == 7 && key_dest == key_menu && updates);
	state = OF_WIFI_OFF; i = now; assert (!UDP_WaitForWifi () && now - i < 62 && !strcmp (m_return_reason, "No Wi-Fi"));
	joins_at = now + 9; assert (UDP_WaitForWifi () && !UDP_GetAddrFromName ("quake.example:27500", &a) && !strcmp (UDP_AddrToString (&a), "1.2.3.4:27500"));
	assert (UDP_GetAddrFromName ("nobody.example", &a) == -1);

	// Search: everybody here, and the addresses that were given.
	net_server[0].string = "192.0.2.250"; net_server[2].string = "nobody.example";
	assert (UDP_Broadcast (SOCK_SEARCH, buf, 4) == 4 && n_out == 2 && out.ip == 0xc00002fa && out.port == 26000);

	// A game elsewhere, then the ChisLink restarts: the connection ends after a while.
	s = UDP_OpenSocket (0); assert (s == SOCK_GAME && os[1].open && os[2].open);
	arrive (socks[s].os, 0xc00002fa, 26001, 0, 5); assert (UDP_Read (s, buf, 1500, &from) == 12 && UDP_GetSocketPort (&from) == 26001);
	now += 30; assert (UDP_Read (s, buf, 1500, &from) == 0);
	losses++; assert (UDP_Read (s, buf, 1500, &from) == -1);
	UDP_CloseSocket (s);

	// After hosting, all sockets are taken: joining takes the one of the search.
	UDP_Listen (true); assert (UDP_CheckNewConnections () == -1 && UDP_Broadcast (SOCK_SEARCH, buf, 4));
	assert (os[1].open && os[2].open); s = UDP_OpenSocket (0); assert (s == SOCK_GAME && !socks[SOCK_SEARCH].os);
	i = opens; UDP_Read (SOCK_SEARCH, buf, 99, &from); assert (opens == i + 1); UDP_Read (SOCK_SEARCH, buf, 99, &from); assert (opens == i + 1);
	UDP_CloseSocket (s); UDP_Listen (false); assert (!os[1].open && !os[2].open);

	// Hosting: new players and the packets of two of them on one port.
	UDP_Listen (true); assert (UDP_CheckNewConnections () == -1);
	p = socks[SOCK_SERVER].os; assert (os[p].port == 26000);
	s = UDP_OpenSocket (net_hostport); q = UDP_OpenSocket (net_hostport); assert (s >= SOCK_PLAYER && q >= SOCK_PLAYER && s != q);
	MakeAddr (&a, 0x7f000002, 1000); UDP_Connect (s, &a); MakeAddr (&b, 0x7f000002, 1001); UDP_Connect (q, &b);
	arrive (p, 0x7f000002, 1001, 0, 1); arrive (p, 0x7f000002, 1000, 0, 2); arrive (p, 0x7f000002, 1001, 0, 3);
	arrive (p, 0x7f000009, 1000, 0, 4); arrive (p, 0x7f000009, 1000, 0x80, 5);
	assert (UDP_Read (s, buf, 1500, &from) == 12 && buf[1] == 2 && !UDP_AddrCompare (&from, &a) && !UDP_Read (s, buf, 1500, &from));
	assert (UDP_Read (q, buf, 1500, &from) == 12 && buf[1] == 1 && UDP_Read (q, buf, 1500, &from) == 12 && buf[1] == 3);
	assert (UDP_CheckNewConnections () == SOCK_SERVER && UDP_Read (SOCK_SERVER, buf, 1500, &from) == 12 && buf[1] == 5);
	assert (UDP_CheckNewConnections () == -1);
	UDP_Write (q, buf, 9, &b); assert (out.sock == p && out.port == 1001 && out.len == 9);
	UDP_GetSocketAddr (s, &from); assert (!strcmp (UDP_AddrToString (&from), "192.168.1.5:26000"));

	// More than fits waits in the OS, in order; one who left takes nothing with them.
	for (i = 0; i < 40; i++) arrive (p, 0x7f000002, 1000 + (i & 1), 0, i);
	UDP_CheckNewConnections (); UDP_CloseSocket (q);
	for (i = 0; i < 20; i++) { assert (UDP_Read (s, buf, 1500, &from) == 12 && buf[1] == 2 * i); }
	assert (!UDP_Read (s, buf, 1500, &from) && !n_in);

	// The ChisLink restarts: the same port again, the players stay.
	losses++; os[p].open = 0; os[p].open = 1; UDP_CheckNewConnections (); p = socks[SOCK_SERVER].os; assert (os[p].open && os[p].port == 26000);
	arrive (p, 0x7f000002, 1000, 0, 8); assert (UDP_Read (s, buf, 1500, &from) == 12 && buf[1] == 8);

	UDP_Status (line); assert (!strncmp (line[0], "192.168.1.5 sent ", 17) && !strcmp (line[1], "controller off"));
	UDP_Shutdown (); assert (!os[1].open && !os[2].open);
	puts ("PASS: addresses, missing ChisLink or Wi-Fi, search, joining, hosting, new sockets after a loss");
	return 0;
}
