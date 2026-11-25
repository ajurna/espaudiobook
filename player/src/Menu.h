#pragma once
#include <lvgl.h>

// Library browser: a full-screen list on its own LVGL screen. Home (Now playing, Continue listening, Up next in
// series, Authors, On this card) -> author -> series -> book. Lists come from the sidecar's /menu routes, fetched
// by a worker task so the UI task never waits on the network.

void Menu_Init();
void Menu_Show();   // switch to the menu screen; it keeps its place between visits
