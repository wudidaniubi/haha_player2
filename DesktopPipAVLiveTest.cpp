// Phase 10A: ArgParser + LiveApp + Logger
#include "CommandLineOptions.h"
#include "ArgParser.h"
#include "LiveApp.h"
#include "Logger.h"

int main(int argc, char** argv)
{
    CommandLineOptions opts;
    Result r = ArgParser::parse(argc, argv, opts);
    if (!r.success) {
        Logger::error("Error: %s\n", r.message.c_str());
        ArgParser::printUsage();
        return 1;
    }
    if (opts.showHelp) { ArgParser::printUsage(); return 0; }

    // 应用日志控制
    if (opts.quiet) {
        Logger::setLevel(LogLevel::Error);
        Logger::setStatsEnabled(false);
    }
    if (opts.noStats) Logger::setStatsEnabled(false);
    if (!opts.logLevelStr.empty()) {
        if (opts.logLevelStr == "warn") Logger::setLevel(LogLevel::Warn);
        else if (opts.logLevelStr == "error") Logger::setLevel(LogLevel::Error);
    }

    LiveConfig& cfg = opts.config;
    if (!cfg.validate()) return 1;

    LiveApp app;
    r = app.init(cfg);
    if (!r.success) {
        Logger::error("LiveApp init failed: %s\n", r.message.c_str());
        return 1;
    }

    return opts.testStop ? app.runTestStop() : app.run();
}
