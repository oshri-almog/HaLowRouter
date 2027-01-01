// The NAT for UDP on lwIP. See udpnat.h.
//
// lwIP's ip4.c calls its NAT (ip4_napt.c, another object of the prebuilt archive) in two places, and the link flags
// -Wl,--wrap=ip_napt_forward -Wl,--wrap=ip_napt_recv lead both here:
//  - ip_napt_recv, in ip4_input before routing: for a packet to the receiving interface's own address, when that
//    interface has NAT off (an uplink). Nothing found: the packet is the router's own, for its sockets.
//  - ip_napt_forward, in ip4_forward after the TTL: when the outgoing interface has NAT off. It translates only when
//    the incoming one (a LAN) has NAT on. Packets between two LANs with NAT, and answers on their way into a LAN,
//    never get here.
// Both conditions stay as they were. TCP and ping go on to the library, UDP too while there is no room for the table.
// New for all of them: what comes from a LAN with a source address that is not of this LAN is dropped (lanfilter.h
// lanSourceOk), before either NAT makes a way back for it.
//
// ip4_input is called from the tcpip thread only (the library has no core locking: tcpip_input queues every frame for
// it), and so is the sweep timer. So there are no locks; the status reads plain counters.
#include "halow_if.h"   // must be the first include (lwIP struct layout)
#include "udpnat.h"
#include "lanfilter.h"
#include "config.h"
#include "logbuf.h"
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <lwip/pbuf.h>
#include <lwip/netif.h>
#include <lwip/ip4.h>
#include <lwip/prot/ip4.h>
#include <lwip/udp.h>
#include <lwip/timeouts.h>
#include <lwip/sys.h>
#include "cJSON.h"

#define UDPNAT_SWEEP_MS 5000
#define UDPNAT_RETRY_MS 30000   // no room for the table: when to try again

static UdpNat *volatile s_nat = nullptr;      // PSRAM, made with the first UDP packet that needs it, kept
static volatile uint32_t s_nomem = 0;
static volatile uint32_t s_badsrc = 0;

static void sweepT(void *) {
  udpNatSweep(*s_nat, sys_now());
  sys_timeout(UDPNAT_SWEEP_MS, sweepT, nullptr);
}

static bool natReady() {
  static uint32_t tried = 0;
  if (s_nat) return true;
  uint32_t now = sys_now();
  if (s_nomem && now - tried < UDPNAT_RETRY_MS) return false;
  tried = now;
  UdpNat *t = (UdpNat *)heap_caps_malloc(sizeof(UdpNat), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!t) {
    if (!s_nomem) logf("nat: no PSRAM for the UDP table, UDP goes through lwIP's own NAT");
    s_nomem = s_nomem + 1;
    return false;
  }
  udpNatInit(*t, esp_random());
  s_nat = t;
  sys_timeout(UDPNAT_SWEEP_MS, sweepT, nullptr);
  return true;
}

// A UDP port that the router itself uses, or opens later (its DHCP client, services that start after the first device)
static bool ownPort(uint16_t port) {
  static const uint16_t kOwn[] = {53, 67, 68, 5353, 5356, MESHGW_PORT};
  for (uint16_t k : kOwn)
    if (k == port) return true;
  for (const struct udp_pcb *u = udp_pcbs; u; u = u->next)   // also the UDP port forwards' listeners (portfwd.cpp)
    if (u->local_port == port) return true;
  for (int i = 0; i < cfg.pfCount && i < MAX_PORT_FORWARDS; i++)   // ... before they listen
    if (cfg.pf[i].udp && cfg.pf[i].enabled && cfg.pf[i].extPort == port) return true;
  return false;
}

extern "C" err_t __real_ip_napt_forward(struct pbuf *p, struct ip_hdr *iphdr, struct netif *inp, struct netif *outp);
extern "C" void __real_ip_napt_recv(struct pbuf *p, struct ip_hdr *iphdr);

extern "C" err_t __wrap_ip_napt_forward(struct pbuf *p, struct ip_hdr *iphdr, struct netif *inp, struct netif *outp) {
  if (inp->napt && !lanSourceOk(iphdr->src.addr, ip4_addr_get_u32(netif_ip4_addr(inp)), ip4_addr_get_u32(netif_ip4_netmask(inp)))) {
    s_badsrc = s_badsrc + 1;
    return ERR_RTE;
  }
  if (IPH_PROTO(iphdr) != IP_PROTO_UDP || !inp->napt || !natReady()) return __real_ip_napt_forward(p, iphdr, inp, outp);
  // iphdr is p->payload. Not ERR_OK: ip4_forward drops the packet.
  return udpNatOut(*s_nat, (uint8_t *)iphdr, p->len, ip4_addr_get_u32(netif_ip4_addr(outp)), sys_now(), ownPort, esp_random) ==
                 UDPNAT_DROP ? ERR_RTE : ERR_OK;
}

extern "C" void __wrap_ip_napt_recv(struct pbuf *p, struct ip_hdr *iphdr) {
  if (IPH_PROTO(iphdr) != IP_PROTO_UDP || !s_nat) return __real_ip_napt_recv(p, iphdr);
  udpNatIn(*s_nat, (uint8_t *)iphdr, p->len, sys_now());
}

void udpnatJson(cJSON *o) {
  if (!o) return;
  const UdpNat *t = s_nat;
  cJSON_AddBoolToObject(o, "active", t != nullptr);   // false: no UDP from a NAT'd LAN yet, or no_mem
  cJSON_AddNumberToObject(o, "mappings", t ? t->maps : 0);
  cJSON_AddNumberToObject(o, "max_mappings", UDPNAT_MAPS);
  cJSON_AddNumberToObject(o, "peers", t ? t->peers : 0);
  cJSON_AddNumberToObject(o, "max_peers", UDPNAT_PEERS);
  cJSON_AddNumberToObject(o, "idle_s", UDPNAT_IDLE_MS / 1000);
  cJSON_AddNumberToObject(o, "out", t ? t->out : 0);
  cJSON_AddNumberToObject(o, "in", t ? t->in : 0);
  cJSON_AddNumberToObject(o, "created", t ? t->created : 0);
  cJSON_AddNumberToObject(o, "port_changed", t ? t->moved : 0);
  cJSON_AddNumberToObject(o, "refused", t ? t->refused : 0);
  cJSON_AddNumberToObject(o, "expired", t ? t->expired : 0);
  cJSON_AddNumberToObject(o, "evicted", t ? t->evicted : 0);
  cJSON_AddNumberToObject(o, "drop_noport", t ? t->noport : 0);
  cJSON_AddNumberToObject(o, "drop_source", s_badsrc);   // all protocols
  cJSON_AddNumberToObject(o, "no_mem", s_nomem);
}
