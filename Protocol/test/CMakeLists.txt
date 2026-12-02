add_executable(
    telemetry_protocol_test
    TelemetryCodecTest.cpp
)

target_link_libraries(
    telemetry_protocol_test
    PRIVATE
        Protocol
        Catch2::Catch2WithMain
        telemetry_build_options
)

catch_discover_tests(
    telemetry_protocol_test
    TEST_PREFIX "TelemetryCodecTest."
    PROPERTIES TIMEOUT 10
)

# Small reproducible campaigns also run under the strict sanitizer runner.
add_executable(telemetry-codec-fuzz-test TelemetryCodecFuzz.cpp)
target_link_libraries(telemetry-codec-fuzz-test PRIVATE Protocol telemetry_build_options)
foreach(seed IN ITEMS 1 20261202)
    add_test(NAME telemetry_codec_fuzz_${seed}
        COMMAND $<TARGET_FILE:telemetry-codec-fuzz-test> ${seed} 4096)
    set_tests_properties(telemetry_codec_fuzz_${seed} PROPERTIES TIMEOUT 30)
endforeach()
