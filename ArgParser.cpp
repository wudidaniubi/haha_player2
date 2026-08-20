#include "ArgParser.h"
#include "CommandLineOptions.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>

static bool parseInt(const char* s, int& out) {
    if (!s || !*s) return false;
    char* end = nullptr;
    long v = strtol(s, &end, 10);
    if (end == s || *end) return false;
    out = (int)v; return true;
}
static bool parseWH(const char* s, int& w, int& h) {
    if (!s) return false;
    std::string str(s);
    auto pos = str.find('x');
    if (pos == std::string::npos) return false;
    return parseInt(str.substr(0, pos).c_str(), w)
        && parseInt(str.substr(pos+1).c_str(), h);
}

namespace ArgParser {

void printUsage() {
    printf("Usage: DesktopPipAVLiveTest [options]\n");
    printf("  --pip-w N        PIP width (even, default 320)\n");
    printf("  --pip-h N        PIP height (even, default 180)\n");
    printf("  --pip-x N        PIP x position\n");
    printf("  --pip-y N        PIP y position\n");
    printf("  --out WxH        Output resolution (default 1280x800)\n");
    printf("  --fps N          Frame rate (default 30)\n");
    printf("  --bitrate N      Video bitrate (default 4000000)\n");
    printf("  --gop N          GOP size (default 15)\n");
    printf("  --no-pip         Disable camera PIP\n");
    printf("  --no-mic         Disable microphone\n");
    printf("  --url URL        RTMP URL\n");
    printf("  --test-stop      Test stop flow\n");
    printf("  --no-stats       Disable [PIPAV] stats\n");
    printf("  --quiet          Only error output\n");
    printf("  --log-level LV   info/warn/error (default info)\n");
}

Result parse(int argc, char** argv, CommandLineOptions& out) {
    LiveConfig& cfg = out.config;
    for (int i = 1; i < argc; i++) {
        std::string arg(argv[i]);
        auto nextVal = [&](const char* name) -> const char* {
            if (i + 1 >= argc) return nullptr;
            return argv[++i];
        };
        if (arg == "--pip-w") {
            const char* v = nextVal("--pip-w"); if (!v) return Result::fail(ErrorCode::MissingArgumentValue, "--pip-w needs a value");
            int val; if (!parseInt(v, val) || val <= 0) return Result::fail(ErrorCode::InvalidArgument, "--pip-w must be > 0");
            cfg.pipW = val;
        } else if (arg == "--pip-h") {
            const char* v = nextVal("--pip-h"); if (!v) return Result::fail(ErrorCode::MissingArgumentValue, "--pip-h needs a value");
            int val; if (!parseInt(v, val) || val <= 0) return Result::fail(ErrorCode::InvalidArgument, "--pip-h must be > 0");
            cfg.pipH = val;
        } else if (arg == "--pip-x") {
            const char* v = nextVal("--pip-x"); if (!v) return Result::fail(ErrorCode::MissingArgumentValue, "--pip-x needs a value");
            int val; if (!parseInt(v, val) || val < 0) return Result::fail(ErrorCode::InvalidArgument, "--pip-x must be >= 0");
            cfg.pipX = val;
        } else if (arg == "--pip-y") {
            const char* v = nextVal("--pip-y"); if (!v) return Result::fail(ErrorCode::MissingArgumentValue, "--pip-y needs a value");
            int val; if (!parseInt(v, val) || val < 0) return Result::fail(ErrorCode::InvalidArgument, "--pip-y must be >= 0");
            cfg.pipY = val;
        } else if (arg == "--margin-right") {
            const char* v = nextVal("--margin-right"); if (!v) return Result::fail(ErrorCode::MissingArgumentValue, "--margin-right needs a value");
            int val; if (!parseInt(v, val) || val < 0) return Result::fail(ErrorCode::InvalidArgument, "--margin-right must be >= 0");
            cfg.pipMarginR = val;
        } else if (arg == "--margin-bottom") {
            const char* v = nextVal("--margin-bottom"); if (!v) return Result::fail(ErrorCode::MissingArgumentValue, "--margin-bottom needs a value");
            int val; if (!parseInt(v, val) || val < 0) return Result::fail(ErrorCode::InvalidArgument, "--margin-bottom must be >= 0");
            cfg.pipMarginB = val;
        } else if (arg == "--out") {
            const char* v = nextVal("--out"); if (!v) return Result::fail(ErrorCode::MissingArgumentValue, "--out needs a value");
            if (!parseWH(v, cfg.outW, cfg.outH)) return Result::fail(ErrorCode::InvalidArgument, "--out format WxH, e.g. 1280x800");
        } else if (arg == "--fps") {
            const char* v = nextVal("--fps"); if (!v) return Result::fail(ErrorCode::MissingArgumentValue, "--fps needs a value");
            int val; if (!parseInt(v, val) || val <= 0) return Result::fail(ErrorCode::InvalidArgument, "--fps must be > 0");
            cfg.fps = val;
        } else if (arg == "--bitrate") {
            const char* v = nextVal("--bitrate"); if (!v) return Result::fail(ErrorCode::MissingArgumentValue, "--bitrate needs a value");
            int val; if (!parseInt(v, val) || val <= 0) return Result::fail(ErrorCode::InvalidArgument, "--bitrate must be > 0");
            cfg.bitrate = val;
        } else if (arg == "--gop") {
            const char* v = nextVal("--gop"); if (!v) return Result::fail(ErrorCode::MissingArgumentValue, "--gop needs a value");
            int val; if (!parseInt(v, val) || val <= 0) return Result::fail(ErrorCode::InvalidArgument, "--gop must be > 0");
            cfg.gop = val;
        } else if (arg == "--no-pip") {
            cfg.enablePip = false;
        } else if (arg == "--no-mic") {
            cfg.enableMic = false;
        } else if (arg == "--url") {
            const char* v = nextVal("--url"); if (!v) return Result::fail(ErrorCode::MissingArgumentValue, "--url needs a value");
            cfg.url = v;
        } else if (arg == "--test-stop") {
            out.testStop = true;
        } else if (arg == "--no-stats") {
            out.noStats = true;
        } else if (arg == "--quiet") {
            out.quiet = true;
        } else if (arg == "--log-level") {
            const char* v = nextVal("--log-level"); if (!v) return Result::fail(ErrorCode::MissingArgumentValue, "--log-level needs a value");
            std::string lv(v);
            if (lv != "info" && lv != "warn" && lv != "error")
                return Result::fail(ErrorCode::InvalidArgument, "--log-level must be info, warn, or error");
            out.logLevelStr = lv;
        } else if (arg == "--help" || arg == "-h") {
            out.showHelp = true; return Result::ok();
        } else {
            return Result::fail(ErrorCode::InvalidArgument, "unknown argument: " + arg);
        }
    }
    return Result::ok();
}

} // namespace ArgParser
