#pragma once
#include "Arduino.h"

// The only door to BookOrbit: the device has no BookOrbit client, everything goes through the sidecar.

class NetworkClientSecure;
// Once, early in setup: moves mbedTLS's buffers to PSRAM. The sidecar is SIDECAR_URL (http or https).
void Sidecar_Init();
bool Sidecar_IsSecure();
// Makes a TLS client check the server certificate (Mozilla's root CAs, and the host name) on every connect: the
// audio library's own stream client is set up insecure. Rebuilds the client, so call it before it is first used.
void Sidecar_Trust(NetworkClientSecure& client);

// Offline is no Wi-Fi, or Wi-Fi with no sidecar behind it (a phone hotspot, a network away from home). Every
// request below checks this first, so nothing waits out a 30 s timeout when the sidecar cannot answer.
// It may probe /healthz (2 s at most), so call it from a worker task, not the UI task.
bool Sidecar_Online();
// The last thing known, without probing: for the UI task.
bool Sidecar_KnownOnline();
// status, when given: the HTTP status, or 0 when nothing answered (offline, or the connection failed) - so a
// caller can tell "try again later" from "the sidecar said no".
String Sidecar_Get(const char* path, int* status = NULL);
String Sidecar_Put(const char* path, const char* body, int* status = NULL);
String Sidecar_Post(const char* path, const char* body, int* status = NULL);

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
