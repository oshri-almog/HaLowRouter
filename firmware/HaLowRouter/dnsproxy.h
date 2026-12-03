// Minimal DNS forwarder: listens on UDP/53 on the LAN addresses, answers
// "<hostname>", "<hostname>.lan" and "router.lan" locally, as well as the
// reachable devices and router units of the client list ("<name>.lan"), and
// relays everything else to the upstream DNS servers.
#pragma once

void dnsProxyBegin();
