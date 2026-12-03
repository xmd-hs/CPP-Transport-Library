#pragma once
#include <cstdint>
#include <cstddef>
#include <limits>
#if __cplusplus >= 201703L || (defined(_MSVC_LANG) && _MSVC_LANG >= 201703L)
#include <charconv>
#endif

namespace transport { namespace compat {
// Identical strict decimal semantics in both builds. No allocation/exceptions.
inline bool parseUnsigned(const char *data, size_t length, uint64_t *out) {
    if(!data || !out || !length)return false;
#if __cplusplus >= 201703L || (defined(_MSVC_LANG) && _MSVC_LANG >= 201703L)
    uint64_t value=0;
    const auto result=std::from_chars(data,data+length,value);
    if(result.ec!=std::errc() || result.ptr!=data+length)return false;
#else
    uint64_t value=0;
    for(size_t i=0;i<length;++i) {
        const unsigned digit=static_cast<unsigned char>(data[i])-'0';
        if(digit>9 || value>(std::numeric_limits<uint64_t>::max()-digit)/10)return false;
        value=value*10+digit;
    }
#endif
    *out=value;return true;
}
} }
