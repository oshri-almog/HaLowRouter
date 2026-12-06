// Station-to-station relay on the HaLow AP (BASE).
//
// The radio stack hands every frame a station sends to the AP up to lwIP, frames meant for
// another station of the same AP included, and nothing sends them back out: lwIP does not
// forward out of the interface a packet came in on and has no proxy ARP. Without this relay
// the stations of one BASE reach the BASE but not each other.
//
// The relay sits in the tcpip_input wrap (uplinks.cpp, Heltec builds), in the radio's data-path
// task, before lwIP:
//  - a frame for another associated (authorized) station is taken over and sent back into the
//    BSS from the tcpip thread (the AP's own linkoutput: the radio picks the receiver from the
//    destination, the sender stays the source);
//  - a broadcast / multicast frame from a station is copied and the copy sent back into the
//    BSS, and the original still goes to the BASE's own lwIP (ARP, DHCP server).
// Never relayed: EAPOL, bridge link-local groups (01:80:C2:00:00:0X), DHCP to the server port
// (67: only the BASE serves DHCP), IPv6 duplicate-address checks (neighbour solicitations from
// ::), frames from a sender that is not an authorized station.
//
// A relayed group frame also reaches the station that sent it. The radio stack drops a group
// frame carrying a station's own address as the source; in case it does not, the IPv6
// duplicate-address checks (which a station would take as another host claiming its address)
// are not relayed and are counted in "skipped". A station's own gratuitous ARP coming back is
// harmless.
//
// Only in HaLow AP mode (in mesh the radio stack forwards itself) and only with
// halow.ap_isolate off, which applies at once, without a restart. One BASE's stations only:
// several BASEs (multi-gateway) are separate networks even with the same subnet.
//
// The Morse backend has no AP: nothing of this is compiled there (build.ps1 checks that).
#pragma once
#include "halow_if.h"

struct pbuf;
struct netif;
struct cJSON;

#if !HLR_HALOW_MORSE
// tcpip_input wrap, any driver thread: true = the relay took the frame (the caller returns
// ERR_OK and must not touch p again), false = lwIP gets it as usual.
// (extern "C": build.ps1 looks for it)
extern "C" bool bssRelayInput(struct pbuf *p, struct netif *inp);
// netLoop, every pass (loop task): on / off from the config, station snapshot. apNif = the
// running HaLow AP interface, or nullptr when HaLow is not an AP or not started.
void bssRelayLoop(struct netif *apNif);
// netStatusJson (loop task / web server): halow.relay
void bssRelayStatus(cJSON *halow);
#endif
