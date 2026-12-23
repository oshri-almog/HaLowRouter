// Management tunnels (docs/MGMT.md §12, caps.mgmt.tunnel): the unit on an agent's USB (the "via
// unit") opens a TCP connection to another unit from its own stack and splices the bytes, for units
// the agent cannot reach by address. The request inside is the destination's own signed request; the
// agent and the via unit only carry it.
//
// A lease (signed POST /api/mgmt/tunnel) gives the opener (the request's source address) a port and
// a 16-byte token for ttl_s seconds: one lease per opener address (a new one replaces the old one and
// closes its connections), at most 2 at once. The opener then connects to that port and sends one
// line, `HLRT1 <token> <dest-ip> <dest-port>\r\n` (at most 128 bytes, within 5 s); the via unit
// answers `HLRT1 OK\r\n` and splices both ways (tcprelay.h: tcp_recved backpressure, 30 s idle
// timeout), or `HLRT1 ERR <code> <text>\r\n` and closes. Destinations: port 80 of a unit in the
// clients tree (clientsUnitAddrs) or of the HaLow uplink's gateway. At most 4 connections per lease
// and 8 in all. The listener stays up while the unit is paired (so a connection with a stale lease,
// also after a restart, is answered `ERR token` rather than refused), and otherwise only while a lease
// or a connection exists.
//
// The lease table, the listener and the connections live in the lwIP tcpip thread; the loop task
// reaches them through tcpip_api_call (tunnelOpen / tunnelClose) and reads plain counters.
#pragma once
#include <Arduino.h>

static const uint16_t TUNNEL_TTL_MIN_S = 60, TUNNEL_TTL_MAX_S = 600, TUNNEL_TTL_DEFAULT_S = 300;
static const int TUNNEL_MAX_LEASES = 2;
static const int TUNNEL_MAX_CONNS = 4;   // per lease
static const int TUNNEL_MAX_ALL = 8;     // tunnelled connections in all

enum TunnelOpenResult : uint8_t { TO_OK, TO_MEMORY, TO_BUSY, TO_LISTEN };

// Loop task. A lease for `opener` (network order) for ttlS seconds, with a token made here (out:
// 16 bytes). port: the listener's. TO_MEMORY below the memory guard's floors (memguardTunnelRoom),
// TO_BUSY when 2 other openers hold a lease, TO_LISTEN when no port could be bound.
TunnelOpenResult tunnelOpen(uint32_t opener, uint16_t ttlS, uint8_t token[16], uint16_t &port);
// Loop task. The opener's lease and its connections; false when it had no lease.
bool tunnelClose(uint32_t opener);
// Loop task. Every lease and connection (the local admin, a re-key); the number of leases.
int tunnelCloseAll();
// Loop task, also setup() after portFwdBegin() (the port forwards take their ports first): the
// listener kept up (paired) or not (unpaired: every lease and connection ends too)
void tunnelListen(bool on);
// Loop task: keeps the allowed destinations fresh while a lease exists.
void tunnelLoop();
// sys.mgmt.tunnel = {leases, conns, refused, refused_by:{token, dest, busy, memory, connect}, bytes_in,
// bytes_out, opened, port, list:[{from, expires_s, conns}]}
void tunnelStatusJson(void *mgmtObj);
