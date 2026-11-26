#pragma once
#include "Arduino.h"

// The only door to BookOrbit: the device has no BookOrbit client, everything goes through the sidecar.
String Sidecar_Get(const char* path);
String Sidecar_Put(const char* path, const char* body);

// Bytes on the card, because the audio library builds its own request line and cannot add a header.
// cancel: polled between blocks; when it turns true the download stops and the partial file is removed.
// progress: when given, the bytes received so far, updated as they arrive (for a progress screen).
long Sidecar_Download(const char* path, const char* saveTo, const volatile bool* cancel = NULL,
                      volatile long* progress = NULL);
// The download in flight (or the last one): ms spent waiting on the network and on card writes, so a slow
// download says which of the two is holding it up.
void Sidecar_DownloadTimes(uint32_t* netMs, uint32_t* cardMs);
void Sidecar_StreamUrl(char* out, int n, const char* bookId, int chapter, int fromMs);

// Percent-encodes a query value (author and series names carry spaces, ':' and UTF-8).
String Sidecar_UrlEncode(const char* s);
