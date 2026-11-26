#pragma once
#include "Arduino.h"

// Favourite authors, series and books, kept in NVS so they outlive a reboot and a card format.
// Only the menu's worker task calls these (it builds every list), so there is no lock.

#define MAX_FAVOURITES 50

struct Favourite {
    char kind;          // 'A' author, 'S' series, 'b' book
    char id[16];        // b
    char author[64];    // A, S, b
    char series[96];    // S, b ("" outside a series)
    char title[64];     // b
};

void Fav_Init();
int Fav_Count();
const Favourite* Fav_Get(int i);
// Identity: an author by name, a series by author + name, a book by id.
bool Fav_Has(char kind, const char* id, const char* author, const char* series);
bool Fav_Toggle(const Favourite& f);   // true when it is now a favourite
