#pragma once
#include <string>

struct LhmStatus {
    bool installed = false;
    bool downloading = false;
};

LhmStatus lhmGetStatus();
void lhmStartDownload();
bool lhmLaunch();