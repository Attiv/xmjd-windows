#pragma once

#include <windows.h>
#include <functional>

int runVoiceDialog(HINSTANCE instance, bool selfTest, std::function<bool(HWND)> preview = {}, bool backgroundTest = false);
