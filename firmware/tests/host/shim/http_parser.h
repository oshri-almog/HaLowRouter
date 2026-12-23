// The subset of http_parser's method map the parser needs (contiguous, as the parser indexes it)
#pragma once
#define HTTP_METHOD_MAP(XX) \
  XX(0, DELETE, DELETE)     \
  XX(1, GET, GET)           \
  XX(2, HEAD, HEAD)         \
  XX(3, POST, POST)         \
  XX(4, PUT, PUT)           \
  XX(5, OPTIONS, OPTIONS)   \
  XX(6, PATCH, PATCH)
enum http_method {
#define XX(num, name, string) HTTP_##name = num,
  HTTP_METHOD_MAP(XX)
#undef XX
};
