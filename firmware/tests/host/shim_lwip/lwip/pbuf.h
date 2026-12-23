// Host test shim: the part of lwIP's pbuf API the relay uses (implemented in relay_test.cpp)
#pragma once
#include <stdint.h>
#include <stddef.h>
typedef int8_t err_t;
typedef uint8_t u8_t;
typedef uint16_t u16_t;
typedef uint32_t u32_t;
#define ERR_OK 0
#define ERR_MEM -1
#define ERR_VAL -6
#define ERR_ABRT -13
#define ERR_RST -14
#define ERR_CLSD -15
typedef enum { PBUF_RAW = 0 } pbuf_layer;
typedef enum { PBUF_RAM = 0, PBUF_POOL = 1 } pbuf_type;
struct pbuf {
  struct pbuf *next;
  void *payload;
  u16_t tot_len;
  u16_t len;
  u16_t ref;
  bool psram;     // test: allocated as PBUF_RAM (PSRAM on the unit)
};
struct pbuf *pbuf_alloc(pbuf_layer l, u16_t len, pbuf_type t);
u8_t pbuf_free(struct pbuf *p);
void pbuf_ref(struct pbuf *p);
void pbuf_cat(struct pbuf *h, struct pbuf *t);
err_t pbuf_copy(struct pbuf *to, const struct pbuf *from);
