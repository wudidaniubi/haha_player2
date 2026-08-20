#pragma once
#include "Result.h"

struct CommandLineOptions;

namespace ArgParser {
    Result parse(int argc, char** argv, CommandLineOptions& out);
    void printUsage();
}
