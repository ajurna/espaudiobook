#pragma once
#include <ArduinoJson.h>
#include <esp_heap_caps.h>

// ArduinoJson 7 allocates in small pieces (a pool page, then every string on its own), and the ESP32 puts small
// allocations in internal RAM - the same few tens of KB the SD driver's DMA buffers, Wi-Fi and the audio
// decoder need. A 71-chapter book's list parsed there left the card unable to read ("sdmmc_read_sectors: not
// enough mem") and the next request unable to open a socket. Documents built with this live in PSRAM instead:
//     JsonDocument doc(PsramJson());
struct PsramJsonAllocator : ArduinoJson::Allocator {
    void* allocate(size_t size) override {
        void* p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
        return p ? p : malloc(size);
    }
    void deallocate(void* ptr) override {
        heap_caps_free(ptr);
    }
    void* reallocate(void* ptr, size_t size) override {
        void* p = heap_caps_realloc(ptr, size, MALLOC_CAP_SPIRAM);
        return p ? p : realloc(ptr, size);
    }
};

inline ArduinoJson::Allocator* PsramJson() {
    static PsramJsonAllocator allocator;
    return &allocator;
}
