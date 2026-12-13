#pragma once
// Standalone build of the production car sources without renderer or editor services.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <mutex>
#include <atomic>
#include <optional>
#include <numeric>
#include <bit>
#include <map>
#include "logging/Log.h"
#undef SP_LOG_INFO
#undef SP_LOG_WARNING
#undef SP_LOG_ERROR
#define SP_LOG_INFO(...) ((void)0)
#define SP_LOG_WARNING(...) do { std::fprintf(stderr, __VA_ARGS__); std::fputc('\n', stderr); } while (0)
#define SP_LOG_ERROR SP_LOG_WARNING
