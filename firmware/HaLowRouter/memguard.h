// Internal-RAM guard for the HaLow data path.
//
// Every Morse Micro data packet (HaLow TX and RX) is allocated from internal RAM
// (mmosal_malloc -> pvPortMalloc -> INTERNAL|8BIT) and the packet pools are limited
// only by count (64 per direction, ~1.7 KB each, i.e. more than the whole free
// internal heap). When LAN clients offer more traffic than the HaLow link drains,
// packets pile up until internal RAM is gone (seen on the bench: free internal heap
// 100 KB -> under 1 KB with one phone on the Wi-Fi AP), and anything else that needs
// internal RAM (Wi-Fi, USB, SPI DMA, TLS...) starts failing.
//
// The guard is admission control on that path, wired in with linker --wrap (see
// build.ps1 / README), no SDK changes:
//   - new HaLow TX data packets (LAN -> HaLow IP traffic, only allocated by mmipal's
//     netif output) are refused below HLR_MG_TX_FLOOR free internal RAM, and small ones
//     (TCP ACKs, ARP, DHCP, DNS) only below the lower HLR_MG_TX_SMALL_FLOOR: lwIP drops
//     the packet (ERR_MEM) instead of queueing it;
//   - mmipal's netif output waits at most HLR_MG_TXWAIT_MS (stock: 1000 ms) for the
//     driver to accept data, and not at all right after such a wait timed out, so a
//     paused HaLow link cannot stall the lwIP thread (and with it DHCP, DNS, the web UI
//     and HaLow RX delivery);
//   - last resort: below HLR_MG_RX_FLOOR, 3 of 4 new HaLow RX frames are dropped.
// The Wi-Fi driver's own transmit buffers (also internal RAM) are capped separately in
// netmgr.cpp (wifiPreInit). Counters are reported in the status JSON ("mem").
#pragma once
#include <stdint.h>

struct cJSON;

void memguardHalowUp();           // the HaLow chip booted: its UMAC stats can be read
void memguardTxHold(bool on);     // while on, new HaLow TX data frames are refused (station restart)
void memguardJson(cJSON *obj);    // fills the status "mem" object
bool memguardChanged();           // counters changed since the last call (debug logging)
void memguardLog();               // one log line with the counters
// Admission of optional work that holds buffers (a management tunnel lease or connection, tunnel.h):
// false below the bulk HaLow TX floor of free internal RAM (HLR_MG_TX_FLOOR, so a tunnel never opens
// where HaLow data would already be refused), or with PSRAM fitted under 1 MB of it free (lwIP's
// buffers live there). Any task.
bool memguardTunnelRoom();
