#pragma once

// Thread / callback backend: nested completions on the reactor, no coroutines.
// Selected when CLDT_USE_COROUTINES is off.

#include "async/Types.h"
