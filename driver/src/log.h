// Tiny file logger. Never call from the ASIO realtime thread.
#pragma once

#include <string>

void log_open(const std::wstring &path);
void logf(const char *fmt, ...);
