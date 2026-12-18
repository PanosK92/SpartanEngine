/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

// xcode prefixes every source with this header, the c sources (mimalloc, lz4, lzma) must not see it
#ifdef __cplusplus

// memory
#include "../memory/memory_overrides.h"

// std (lean, ubiquitous-only)
#include <string>
#include <string_view>
#include <algorithm>
#include <type_traits>
#include <memory>
#include <limits>
#include <cassert>
#include <cstdint>
#include <cctype>
#include <cmath>
#include <bit>
#include <numeric>
#include <optional>
#include <functional>
#include <atomic>
#include <mutex>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <set>
#include <cstdio>
#include <array>
#include <vector>
#include <cstdarg>
#include <cstring>
#include <chrono>
#include <utility>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <future>
#include <any>
#include <span>
#include <memory_resource>
#include <deque>
//===========================

// common
#include "portability.h"
#include "core/definitions.h"
#include "engine.h"
#include "event.h"
#include "settings.h"
#include "timer.h"
#include "../file_system/file_system.h"
#include "stopwatch.h"
#include "../logging/log.h"
SP_WARNINGS_OFF
#include "../../third_party/pugixml/pugixml.hpp"
SP_WARNINGS_ON

// math
#include "../math/vector2.h"
#include "../math/vector3.h"
#include "../math/vector4.h"
#include "../math/quaternion.h"
#include "../math/ray.h"
#include "../math/ray_hit_result.h"
#include "../math/rectangle.h"
#include "../math/bounding_box.h"
#include "../math/matrix.h"
#include "../math/frustum.h"
#include "../math/plane.h"
#include "../math/helper.h"

#endif // __cplusplus
