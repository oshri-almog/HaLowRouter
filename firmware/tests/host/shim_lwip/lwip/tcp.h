// Host test shim: the part of lwIP's raw TCP API the relay uses (implemented in relay_test.cpp)
#pragma once
#include "lwip/pbuf.h"
#define TCP_MSS 1460
#define TCP_WND 65535
#define TCP_SND_BUF 65535
#define TCP_WRITE_FLAG_COPY 0x01
#define LWIP_TCP_KEEPALIVE 1
#define SOF_KEEPALIVE 0x08
typedef struct ip_addr { uint32_t addr; } ip_addr_t;
struct tcp_pcb;
typedef err_t (*tcp_recv_fn)(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err);
typedef err_t (*tcp_sent_fn)(void *arg, struct tcp_pcb *tpcb, u16_t len);
typedef void (*tcp_err_fn)(void *arg, err_t err);
typedef err_t (*tcp_poll_fn)(void *arg, struct tcp_pcb *tpcb);
typedef err_t (*tcp_connected_fn)(void *arg, struct tcp_pcb *tpcb, err_t err);
struct tcp_pcb {
  void *arg;
  tcp_recv_fn recv;
  tcp_sent_fn sent;
  tcp_err_fn errf;
  tcp_poll_fn poll;
  u8_t pollinterval;
  u8_t so_options;
  u32_t keep_idle, keep_intvl, keep_cnt;
  u32_t snd_buf;
  // test state
  int id;
  const char *name;
  struct TestSide *t;
};
#define tcp_sndbuf(pcb) ((pcb)->snd_buf)
#define ip_set_option(pcb, opt) ((pcb)->so_options |= (opt))
void tcp_arg(struct tcp_pcb *pcb, void *arg);
void tcp_recv(struct tcp_pcb *pcb, tcp_recv_fn f);
void tcp_sent(struct tcp_pcb *pcb, tcp_sent_fn f);
void tcp_err(struct tcp_pcb *pcb, tcp_err_fn f);
void tcp_poll(struct tcp_pcb *pcb, tcp_poll_fn f, u8_t interval);
err_t tcp_write(struct tcp_pcb *pcb, const void *data, u16_t len, u8_t flags);
err_t tcp_output(struct tcp_pcb *pcb);
void tcp_recved(struct tcp_pcb *pcb, u16_t len);
err_t tcp_shutdown(struct tcp_pcb *pcb, int shut_rx, int shut_tx);
err_t tcp_close(struct tcp_pcb *pcb);
void tcp_abort(struct tcp_pcb *pcb);
err_t tcp_connect(struct tcp_pcb *pcb, const ip_addr_t *ip, u16_t port, tcp_connected_fn f);
