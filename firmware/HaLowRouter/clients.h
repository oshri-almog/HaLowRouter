// Client registry and network-wide client list.
//
// Each unit keeps a table of the devices on its LAN interfaces (DHCP leases,
// hostnames captured from DHCP requests, Wi-Fi / HaLow associations, the ARP
// table) and, when sys.share_clients is on, exchanges it with the other units
// over UDP port 5356 so every unit can show every device in the network.
#pragma once
#include <Arduino.h>

// Interface a device is attached to. Values match netmgr's LAN indexes; new
// kinds (e.g. a USB network interface) are appended, the API uses the names.
enum ClientIf : uint8_t { CIF_ETH = 0, CIF_WIFI = 1, CIF_HALOW = 2, CIF_USB = 3, CIF_COUNT = 4 };
const char *clientIfName(uint8_t iface);   // "eth" | "wifi" | "halow" | "usb"

static const uint16_t CLIENTS_PORT = 5356;
static const size_t CLIENT_HOST_MAX = 32;   // sanitised hostname length

void clientsBegin();   // after netBegin(): installs the DHCP hooks, opens port 5356 if sharing is on
void clientsLoop();    // from loop(): protocol, association refresh, DNS table

// A DHCP server was (re)started (any task but the tcpip thread): hook it now instead of at the
// next 5 s scan, so its first requests already get the addresses kept across restarts (dhcpkeep.h).
void clientsDhcpServerStarted();
void clientsDhcpServerStartedT();   // the same, from the tcpip thread: hooks inline
// Several gateways on one mesh (meshgw.cpp), tcpip thread only:
struct udp_pcb;
struct pbuf;
// The hooked DHCP server of LAN lan (ClientIf) whose layout dhcpkeep recognises.
bool clientsDhcpServerT(int lan, void **arg, struct udp_pcb **pcb);
struct netif;
// A hooked DHCP server serving netif n whose layout dhcpkeep does NOT recognise.
bool clientsDhcpServerUnrecognisedT(struct netif *n);
// Run a built request through that server's hook as if received on LAN lan; always frees p.
// false: no such server.
bool clientsDhcpInjectT(int lan, struct pbuf *p);

// A DHCP server handed out `ip` to `mac` (any task).
void clientsNoteLease(uint8_t iface, const uint8_t mac[6], uint32_t ip);
// Hostname of a local device, "" if unknown (any task). Returns false if unknown.
bool clientsHostname(uint8_t iface, const uint8_t mac[6], char *out, size_t n);

// Resolve "<name>" or "<name>.lan" to a device / unit reachable from this unit.
// Called from the tcpip thread by the DNS proxy; ip is in network byte order.
bool clientsDnsLookup(const char *qname, uint32_t *ip);

// GET /api/clients (and the console's `clients`). watch (?watch=1): the caller is a viewer, so
// the link probes run while it polls (and for 60 s after).
String clientsJson(bool watch = false);

// Loop task (the management tunnels, tunnel.h): the addresses of the other units in the merged view
// (their WAN addresses, a child unit's address as its parent lists it, and the parent's address of
// each unit whose parent is a unit in the view: its WAN gateway), network order, at most max; the
// count written.
int clientsUnitAddrs(uint32_t *out, int max);

// Loop task (the TFT display): the routers (units, this one first) and devices in the merged
// network view, without building the JSON. names may be nullptr; up to maxNames are copied.
int clientsNetworkCounts(int *devices, char (*names)[24], int maxNames);

// Any task: the WAN now reaches another parent (e.g. the HaLow STA moved to another BASE).
// The view learned from the old parent is dropped and a REPORT goes to the new one at once.
void clientsUplinkChanged();

// REPORT counters (loop task): out[0] REPORTs received with nr 0, [1] with nr 1, [2] NETWORK
// replies sent, [3] REPORTs sent to an nr-0 destination (our gateway), [4] to an nr-1 one.
void clientsReportStats(uint32_t out[5]);

// Keep [A-Za-z0-9-], map '_' and ' ' to '-', drop everything else, stop at the
// first '.', trim '-' at both ends, at most CLIENT_HOST_MAX characters.
// Returns the length written to out (always NUL-terminated).
size_t clientsSanitizeName(const char *in, size_t len, char *out, size_t n);
