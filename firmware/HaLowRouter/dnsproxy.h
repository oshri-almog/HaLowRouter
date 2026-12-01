// Minimal DNS forwarder: listens on UDP/53 on the LAN addresses, answers
// "<hostname>", "<hostname>.lan" and "router.lan" locally, and relays
// everything else to the upstream DNS servers.
#pragma once

void dnsProxyBegin();
