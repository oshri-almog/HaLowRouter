// MeshCore repeater on the LoRa radio (lora.mode = meshcore), see lora.h and docs/LORA.md.
// lora.cpp brings the radio up with the MeshCore radio settings and then hands it over here.
#pragma once
#include "lora.h"

#if HLR_HAS_LORA
class PhysicalLayer;
// rxTimeoutInf: the chip's "receive forever" timeout value (RADIOLIB_<chip>_RX_TIMEOUT_INF)
bool meshStart(PhysicalLayer *radio, uint32_t rxTimeoutInf, const LoraRf &rf, String &err);   // loop task, once
void meshLoop();
void meshStatusJson(void *cjsonLora);   // adds the MeshCore fields to the "lora" status object
String meshConsole(const String &args); // serial `lora mesh ...`
#endif
