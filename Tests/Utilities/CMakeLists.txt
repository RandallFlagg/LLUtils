if(WIN32)
    add_compile_definitions(NOMINMAX)
endif()

add_executable(tests_utilities TestUtilities.cpp TestUnicode.cpp TestOperationContext.cpp TestEvent.cpp TestUtf8.cpp TestPlatformUtility.cpp ../Support/AllocFailure.cpp)
target_link_libraries(tests_utilities PRIVATE Catch2::Catch2WithMain LLUtils::LLUtils Threads::Threads)
add_dependencies(tests_utilities tests_logging_process)
target_compile_definitions(tests_utilities PRIVATE LLUTILS_TEST_PROCESS="$<TARGET_FILE:tests_logging_process>")
option(LLUTILS_TESTS_UNICODE "Build LLUtils utility tests with Unicode native strings" OFF)
if(WIN32)
    if(LLUTILS_TESTS_UNICODE)
        target_compile_definitions(tests_utilities PRIVATE UNICODE _UNICODE)
    endif()
endif()
set_target_properties(tests_utilities PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED YES)
add_test(NAME llutils.utilities COMMAND tests_utilities --reporter compact)
set_tests_properties(llutils.utilities PROPERTIES LABELS "LLUtils;Utilities")

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(tests_utilities PRIVATE
        -Wl,--wrap=popen -Wl,--wrap=dladdr -Wl,--wrap=fdopen
        -Wl,--wrap=gettimeofday -Wl,--wrap=localtime_r)
endif()

# Compile-gate: every public header must compile in the test suite.
add_executable(tests_all_headers TestAllHeaders.cpp)
target_link_libraries(tests_all_headers PRIVATE Catch2::Catch2WithMain LLUtils::LLUtils)
set_target_properties(tests_all_headers PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED YES)
add_test(NAME llutils.all_headers COMMAND tests_all_headers --reporter compact)
set_tests_properties(llutils.all_headers PROPERTIES LABELS "LLUtils;Utilities")
