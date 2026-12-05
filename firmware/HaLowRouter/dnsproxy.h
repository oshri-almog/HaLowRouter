// Minimal DNS forwarder: listens on UDP/53 on the LAN addresses, answers
// "<hostname>", "<hostname>.lan" and "router.lan" locally, as well as the
// reachable devices and router units of the client list ("<name>.lan"), and
// relays everything else to the upstream DNS servers (with several uplinks: the
// active uplink's, sent out through it).
#pragma once
#include <stdint.h>

void dnsProxyBegin();
// Any task: the uplink changed (e.g. another HaLow BASE). Drops the queries still waiting
// for an upstream answer; they went out over the old path, clients retry.
void dnsProxyFlush();
void dnsProxyFlushT();   // the same, inline in the tcpip thread (a routing pass that moved the active uplink)
uint32_t dnsProxyFlushCount();   // any task: dnsProxyFlushT runs since boot (status routing.dns_flushes)
