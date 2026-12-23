#pragma once
#include "Arduino.h"
class NetworkServer {
 public:
  NetworkServer(int = 80) {}
  NetworkServer(IPAddress, int = 80) {}
};
