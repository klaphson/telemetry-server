#ifndef TELEMETRY_LOG_HPP
#define TELEMETRY_LOG_HPP

#include <iostream>
#include <syncstream>

namespace telemetry::logging
{

// All normal stdout messages from Server, Reader and FileStore use the
// same stream buffer. Emit a complete message at the end of the expression.
inline std::osyncstream logInfo()
{
    return std::osyncstream{std::cout};
}

} // namespace telemetry::logging

#endif
