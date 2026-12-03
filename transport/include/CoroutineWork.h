#pragma once

// Compatibility facade: pick exactly one async backend by build flag.
// Implementations live in separate trees — do not mix them in one file.
//   transport/async/thread/     — nested callbacks (default)
//   transport/async/coroutine/  — C++20 co_await continuations

#include "async/Types.h"

#ifdef CLDT_USE_COROUTINES
#include "async/coroutine/AsyncWork.h"
#else
#include "async/thread/AsyncWork.h"
#endif
