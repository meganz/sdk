#pragma once

#include <atomic>
#include <cstdarg>
#include <stdexcept>
#include <string>

#include <mega/log_level_forward.h>
#include <mega/common/logger_forward.h>

namespace mega
{
namespace common
{

// Exception returned by Logger::error().
//
// It is a distinct type rather than std::runtime_error itself because the MSVC 14.4x STL marks the
// standard exception classes [[nodiscard]]. Logger::error() is designed to be called both as
// `throw LogErrorF(...)` and as a plain log statement whose result is dropped. With a nodiscard
// return type every log-only call would raise C4834, which /WX turns into an error. [[nodiscard]]
// is not inherited, so returning this subclass keeps both usages warning-free.
class LoggedError: public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
}; // LoggedError

class Logger
{
    // The name of the subsystem we're logging for.
    const char *mSubsystemName;

public:
    explicit Logger(const char* subsystemName = nullptr);
    
    Logger(const Logger& other) = delete;

    virtual ~Logger() = default;

    Logger& operator=(const Logger& rhs) = delete;

    // Emit an error message.
    LoggedError error(const char* filename, const char* format, unsigned int line, ...) const;

    // Emit a log message.
    void log(const char* filename,
             const std::string& message,
             unsigned int line,
             int severity) const;

    void log(const char* filename,
             const char* format,
             unsigned int line,
             int severity,
             ...) const;

    void logv(std::va_list arguments,
              const char* filename,
              const char* format,
              unsigned int line,
              int severity) const;

    // Check whether messages at this severity have been masked.
    virtual bool masked(int severity) const;
}; // Logger

Logger& logger();

} // common
} // mega

