#pragma once
#include "LiveConfig.h"
#include <string>

struct CommandLineOptions {
    LiveConfig config;
    bool testStop = false;
    bool showHelp = false;
    bool noStats = false;
    bool quiet = false;
    std::string logLevelStr;
    std::string error;
};
