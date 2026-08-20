#pragma once
#include <string>

enum class ErrorCode {
    Ok = 0,
    InvalidArgument,
    MissingArgumentValue,
    ConfigInvalid,
    DesktopOpenFailed,
    CameraOpenFailed,
    AudioOpenFailed,
    VideoEncoderOpenFailed,
    AudioEncoderOpenFailed,
    PusherOpenFailed,
    SessionStartFailed,
    UnsupportedOperation,
    UnknownError
};

struct Result {
    bool success = true;
    ErrorCode code = ErrorCode::Ok;
    std::string message;

    static Result ok() { return {true, ErrorCode::Ok, ""}; }
    static Result fail(ErrorCode c, const std::string& msg) { return {false, c, msg}; }
};
