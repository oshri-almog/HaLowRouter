# HLR_WebServer

A copy of the Arduino-ESP32 3.0.7 `WebServer` library, as the Heltec ESP_HaLow core ships it
(`hardware/heltec/esp_halow/libraries/WebServer`, core commit cf4ba0551d7e5819e9c26c7537f4d08246f1a95e), used by
HaLowRouter's web server (`HaLowRouter/webui.cpp`). LGPL 2.1, as the original (see the headers). The header is renamed
`HlrWebServer.h` so the core's copy is never picked up instead; the class is still `WebServer`.

## Changes (marked `HLR` in the source)

The original form parser (`Parsing.cpp`, `_parseForm`) read the lines of a `multipart/form-data` body with
`readStringUntil()` in loops that ended only when the next part header or boundary arrived. A client that sent the
request headers and the first boundary line, then stalled or closed the connection, therefore kept the calling task
(the firmware's loop task: the web server and the serial console) in that loop for good, while lwIP still answered
ping. Anyone who reached TCP port 80 could do it, before any authentication. Also, a form that did not complete
left its text fields in `_postArgs`, where `arg(name)` and `hasArg(name)` found them before the next request's own
arguments.

- Every form line checks that the client is still connected, allows at most `HLR_FORM_STALL_MS` (20 s) without a byte,
  `HLR_FORM_LINE_MAX` (2048) bytes, and the deadline of the whole form, `HLR_FORM_DEADLINE_MS` (15 min, a firmware
  image over a slow HaLow link included); a text field is at most `HLR_FORM_VALUE_MAX` (64 KB), and more than 16 lines
  in a row that do not start a part (`Content-Disposition`) end the form. A file part already
  gave up on a closed client or after the client's read timeout; it now also checks the deadline every 1 KB.
- A form that fails drops its fields (`_formArgsDrop`), the upload handler gets `UPLOAD_FILE_ABORTED` as before, and
  `handleClient()` answers `400` if the client is still connected, then closes. `_parseRequest()` drops any form
  fields left from an earlier request first.
- A body that is not a form is refused above `HLR_BODY_MAX` (256 KB) and must arrive within `HLR_BODY_DEADLINE_MS`
  (60 s); its reads stop at Content-Length and when the client is gone.
- `hlrWebServerProgress` (a function pointer, `nullptr` by default) is called while a body keeps arriving; the
  firmware feeds its loop watchdog from it (`loopwd.h`).

Removed: the examples, `keywords.txt`. Nothing else differs from the core's copy (`diff -r --strip-trailing-cr` against
it shows only the `HLR` changes and the header name).

## Test

`python firmware/tests/host/run_host_tests.py --original` builds the parser on the PC with a scripted client and a fake
clock (`firmware/tests/host/`) and runs 11 cases: a complete form; the first boundary then closed, then silent; silence
in a part header; a close in a text field; lines that never start a part; a trickle that only the 15-minute deadline
ends; a file part that stops (and the next request's own body); a JSON body over 256 KB and one cut short. With
`--original` it also runs them against the core's own `Parsing.cpp`: 9 of them fail there (6 are still in the parser
after an hour of fake time, and the aborted form's field reaches the next request). On a unit: `hil.py mgmt` tier
`parser`.

