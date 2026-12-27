#pragma once

// Locates the player's own extracted Night of 100 Frights DATA directory on SD.
// This never copies or writes game data.
bool ConfigureWiiUGameDataRoot();

// True when the game runs as an installed title (WUP): all its files are then in the package, under
// /vol/content, and nothing is needed on the SD card. As a WUHB they lie beside it on the card.
bool WiiUInstalled();
// "/vol/content" or the game's folder on the SD card; the files have the same names in both.
const char* WiiUDataFolder();
// The save area of the title (card_wiiu.cpp): ready to use, and written files kept for good.
bool WiiUSaveAreaReady();
void WiiUSaveAreaCommit();

