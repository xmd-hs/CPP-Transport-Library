include_guard(GLOBAL)
include(CheckCXXSourceCompiles)

set(CLDT_MODERN_CPP "AUTO" CACHE STRING "Modern standard library features: AUTO, ON, OFF")
set_property(CACHE CLDT_MODERN_CPP PROPERTY STRINGS AUTO ON OFF)
if(NOT CLDT_MODERN_CPP MATCHES "^(AUTO|ON|OFF)$")
    message(FATAL_ERROR "CLDT_MODERN_CPP must be AUTO, ON or OFF")
endif()

set(CLDT_CPP_STANDARD 14)
if(NOT CLDT_MODERN_CPP STREQUAL "OFF")
    set(CMAKE_CXX_STANDARD 17)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    check_cxx_source_compiles("#include <charconv>
        #include <string_view>
        int main() { std::string_view s=\"123\"; unsigned long long n=0;
        auto r=std::from_chars(s.data(),s.data()+s.size(),n);
        return r.ec!=std::errc() || n!=123; }" CLDT_HAS_MODERN_LIBRARY)
    if(CLDT_HAS_MODERN_LIBRARY)
        set(CLDT_CPP_STANDARD 17)
    elseif(CLDT_MODERN_CPP STREQUAL "ON")
        message(FATAL_ERROR "Modern mode requires C++17 string_view and integer from_chars")
    endif()
endif()
set(CLDT_COROUTINE_BACKEND "AUTO" CACHE STRING "Coroutine continuations: AUTO, ON, OFF")
set_property(CACHE CLDT_COROUTINE_BACKEND PROPERTY STRINGS AUTO ON OFF)
if(NOT CLDT_COROUTINE_BACKEND MATCHES "^(AUTO|ON|OFF)$")
    message(FATAL_ERROR "CLDT_COROUTINE_BACKEND must be AUTO, ON or OFF")
endif()
set(CLDT_USE_COROUTINES OFF)
if(NOT CLDT_COROUTINE_BACKEND STREQUAL "OFF" AND NOT CLDT_MODERN_CPP STREQUAL "OFF" AND CLDT_HAS_MODERN_LIBRARY)
    set(CMAKE_CXX_STANDARD 20)
    check_cxx_source_compiles("#include <coroutine>
        struct task { struct promise_type {
        task get_return_object(){return {};}
        std::suspend_never initial_suspend() noexcept{return {};}
        std::suspend_never final_suspend() noexcept{return {};}
        void return_void(){} void unhandled_exception(){} }; };
        task run(){co_await std::suspend_never{};co_return;}
        int main(){run();}" CLDT_HAS_COROUTINES)
    if(CLDT_HAS_COROUTINES)
        set(CLDT_CPP_STANDARD 20)
        set(CLDT_USE_COROUTINES ON)
    endif()
endif()
if(CLDT_COROUTINE_BACKEND STREQUAL "ON" AND NOT CLDT_USE_COROUTINES)
    message(FATAL_ERROR "Coroutine mode requires modern mode and working C++20 coroutine support")
endif()
if(CLDT_USE_COROUTINES)
    add_compile_definitions(CLDT_USE_COROUTINES=1)
endif()
set(CMAKE_CXX_STANDARD ${CLDT_CPP_STANDARD})
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
message(STATUS "CLDT C++ mode: ${CLDT_MODERN_CPP}, selected C++${CLDT_CPP_STANDARD}")
message(STATUS "CLDT coroutine continuations: ${CLDT_USE_COROUTINES}")
