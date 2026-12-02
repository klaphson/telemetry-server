add_library(
    Protocol STATIC
    src/TelemetryCodec.cpp
)

target_include_directories(
    Protocol
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(
    Protocol
    PRIVATE
        telemetry_build_options
)

if(BUILD_TESTING)
    add_subdirectory(test)
endif()

if(TELEMETRY_BUILD_LIBFUZZER)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "TELEMETRY_BUILD_LIBFUZZER requires Clang with libFuzzer")
    endif()
    # Compile the actual codec into this target: linking the ordinary Protocol
    # library would omit coverage instrumentation from its implementation.
    add_executable(telemetry-codec-libfuzzer
        test/TelemetryCodecFuzz.cpp src/TelemetryCodec.cpp)
    target_include_directories(telemetry-codec-libfuzzer PRIVATE include)
    target_compile_definitions(telemetry-codec-libfuzzer PRIVATE TELEMETRY_LIBFUZZER)
    target_compile_options(telemetry-codec-libfuzzer PRIVATE
        -Wall -Wextra -Wpedantic -Wconversion -Wshadow
        -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(telemetry-codec-libfuzzer PRIVATE -fsanitize=fuzzer,address,undefined)
endif()
