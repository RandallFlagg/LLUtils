#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <LLUtils/ExceptionFormatter.h>
#include <LLUtils/Logging/Logger.h>
#include "../Support/AllocFailure.h"
#include "../Support/LoggingFixtures.h"
#include "../Support/TempFolder.h"
#include <cerrno>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <latch>
#include <string>
#include <thread>
#include <vector>

namespace
{
    using namespace LLUtils;
    using namespace LLUtils::TestSupport;
    using namespace std::chrono_literals;
    using Catch::Matchers::ContainsSubstring;
}  // namespace

TEST_CASE("Exception records carry the operation scope active when the diagnostic was created", "[logging][exception]")
{
    Runtime run;
    run.sink->text   = false;
    run.sink->fields = LogFields::All;
    run.Start();
    const auto outerId = OperationId::Create();
    const auto innerId = OperationId::Create();
    {
        OperationScope outer(outerId);
        {
            // The innermost scope wins, so this must be attributed to innerId and not to the
            // enclosing outerId. This is the assertion that catches a scope-restore regression.
            OperationScope inner(innerId);
            // Mode::Error with a deep callStackLevel keeps the report minimal, so the record does
            // not depend on how many frames the test framework added above this line.
            Exception nested(Exception::ErrorCode::RuntimeError, "nested", "raised in inner scope", false,
                             Exception::Mode::Error, 64);
        }
        try
        {
            OperationScope inner(innerId);
            throw std::runtime_error("unwind");
        }
        catch (const std::exception&)
        {
            // Unwinding already destroyed the inner scope, so this must fall back to outerId. The
            // ordinary catch-boundary case, and the one that needs correlation to stay correct.
            Exception afterUnwind(Exception::ErrorCode::RuntimeError, "afterUnwind", "raised in outer scope", false,
                                 Exception::Mode::Error, 64);
        }
    }
    // No scope is open, so the fallback reads zero and {operationid} renders as absent.
    Exception unscoped(Exception::ErrorCode::RuntimeError, "unscoped", "raised without a scope", false,
                       Exception::Mode::Error, 64);
    CHECK(OperationScope::Current().value == 0);

    REQUIRE(Logger::Flush() == LogResult::Success);
    const auto output = run.sink->Read();
    REQUIRE(output.size() == 3);
    CHECK(output[0].record.operationId == innerId);
    CHECK(output[1].record.operationId == outerId);
    CHECK(output[2].record.operationId.value == 0);
    CHECK(output[0].record.threadId == PlatformUtility::GetCurrentThreadId());
}

TEST_CASE("Old exception snapshots cannot access a stopped or replacement session", "[logging][exception][concurrency]")
{
    Runtime run;
    std::latch entered(1), release(1);
    auto blocker = Exception::OnException.Subscribe(
        [&](const auto&)
        {
            entered.count_down();
            release.wait();
        });
    run.Start();
    std::jthread notification([] { Exception::OnException.Raise(Exception::EventArgs{.description = "late"}); });
    entered.wait();
    blocker.Unsubscribe();
    CHECK(Logger::Shutdown() == LogResult::Success);
    run.Start();
    release.count_down();
    notification.join();
    REQUIRE(Logger::Flush() == LogResult::Success);
    CHECK(run.sink->Read().empty());
}

TEST_CASE("Logging-originated LLUtils exceptions bypass ordinary exception callbacks", "[logging][exception]")
{
    Runtime run;
    run.Start();
    unsigned observed = 0;
    auto subscription = Exception::OnException.Subscribe([&](const auto&) { ++observed; });
    CHECK(Logger::Log(run.category, LogLevel::Info,
                      []() -> std::string { LL_EXCEPTION(Exception::ErrorCode::RuntimeError, "formatter failure"); }) ==
          LogResult::OutputFailure);
    CHECK(observed == 0);
    CHECK(run.sink->Read().empty());
    LL_EXCEPTION_DONT_THROW(Exception::ErrorCode::RuntimeError, "ordinary failure");
    REQUIRE(Logger::Flush() == LogResult::Success);
    CHECK(observed == 1);
    REQUIRE(run.sink->Read().size() == 1);
    CHECK(run.sink->Read()[0].record.category.Name() == "LLUtils.Exception");
}

TEST_CASE("Exception accessors expose the recorded details", "[logging][exception]")
{
    const Exception exception(Exception::ErrorCode::RuntimeError, "myFunction", "the description", false,
                              Exception::Mode::Error, 64);
    CHECK(std::string(exception.what()) == "the description");
    CHECK(exception.GetDetails().errorCode == Exception::ErrorCode::RuntimeError);
    CHECK(exception.GetDetails().description == "the description");
    CHECK(exception.GetDetails().functionName == "myFunction");
}

TEST_CASE("Exception FromSystemError records the code and message", "[logging][exception]")
{
    const auto exception = Exception::FromSystemError(
        std::error_code(ENOENT, std::generic_category()), "missing file");
    CHECK(exception.GetDetails().errorCode == Exception::ErrorCode::SystemError);
    CHECK(exception.GetDetails().systemError.value() == ENOENT);
    CHECK_THAT(exception.GetDetails().systemErrorMessage,
               ContainsSubstring("no such file", Catch::CaseSensitive::No));
}

TEST_CASE("Exception system-error constructor captures the last system error", "[logging][exception]")
{
#if LLUTILS_PLATFORM == LLUTILS_PLATFORM_WIN32
    const auto  expectedValue    = ERROR_FILE_NOT_FOUND;
    const auto& expectedCategory = std::system_category();
    ::SetLastError(ERROR_FILE_NOT_FOUND);
#else
    const auto  expectedValue    = ENOENT;
    const auto& expectedCategory = std::generic_category();
    errno                        = ENOENT;
#endif
    const Exception exception(Exception::ErrorCode::SystemError, "myFunction", "system failure", true,
                              Exception::Mode::Error, 64);
    CHECK(exception.GetDetails().systemError.value() == expectedValue);
    CHECK(exception.GetDetails().systemError.category() == expectedCategory);
}

TEST_CASE("Exception thread role follows RegisterMainThread", "[logging][exception]")
{
    Exception::RegisterMainThread();
    const Exception mainThread(Exception::ErrorCode::RuntimeError, "fn", "main", false, Exception::Mode::Error, 64);
    CHECK(mainThread.GetDetails().threadRole == Exception::ThreadRole::Main);
    CHECK(mainThread.GetDetails().threadId == PlatformUtility::GetCurrentThreadId());

    std::shared_ptr<Exception::EventArgs> workerDetails;
    std::thread worker([&] {
        const Exception exception(Exception::ErrorCode::RuntimeError, "fn", "worker", false, Exception::Mode::Error,
                                  64);
        workerDetails = std::make_shared<Exception::EventArgs>(exception.GetDetails());
    });
    worker.join();
    REQUIRE(workerDetails != nullptr);
    CHECK(workerDetails->threadRole == Exception::ThreadRole::Worker);
}

TEST_CASE("Exception listeners cannot replace or recurse the original failure", "[logging][exception]")
{
    unsigned observed = 0;
    bool nestedRaised = false;
    auto throwing = Exception::OnException.Subscribe(
        [&](const auto&)
        {
            ++observed;
            throw std::runtime_error("listener failure");
        });
    auto recursing = Exception::OnException.Subscribe(
        [&](const auto&)
        {
            nestedRaised = true;
            const Exception nested(Exception::ErrorCode::RuntimeError, "fn", "nested", false, Exception::Mode::Error,
                                   64);
            (void) nested;
        });
    REQUIRE_NOTHROW(LL_EXCEPTION_DONT_THROW(Exception::ErrorCode::RuntimeError, "original failure"));
    throwing.Unsubscribe();
    recursing.Unsubscribe();
    CHECK(observed >= 1);
    CHECK(nestedRaised);
}

TEST_CASE("Exception report appends text, invalid utf8 and truncation", "[logging][exception]")
{
    using ExceptionFormatting::Report;
    {
        Report report;
        report.Append(std::string_view("a\0b", 3));
        CHECK(report.Take() == "a?b");
    }
    {
        Report report;
        report.Append(std::string_view("\xff\xfe" "abc", 5));
        CHECK_THAT(report.Take(), ContainsSubstring("[invalid text]"));
    }
    {
        Report report;
        report.Append(std::string(ExceptionFormatting::MaxReportBytes + 4096, 'x'));
        report.Append("after truncation");
        report.Append(std::string_view("after truncation view"));
        const auto text = report.Take();
        CHECK_THAT(text, ContainsSubstring("[report truncated]"));
        CHECK(text.find("after truncation") == std::string::npos);
        CHECK(text.find("after truncation view") == std::string::npos);
        CHECK(text.size() <= ExceptionFormatting::MaxReportBytes + 32);
    }
}

TEST_CASE("Exception report stacks include source file and line", "[logging][exception]")
{
    PlatformUtility::StackTraceEntry frame;
    frame.moduleName     = LLUTILS_TEXT("libexample.so");
    frame.name           = LLUTILS_TEXT("exampleFunction");
    frame.sourceFileName = LLUTILS_TEXT("example.cpp");
    frame.address        = 0x1234;
    frame.line           = 42;
    ExceptionFormatting::Report report;
    report.Stack(PlatformUtility::StackTrace{frame}, 64);
    const auto text = report.Take();
    CHECK_THAT(text, ContainsSubstring("libexample.so"));
    CHECK_THAT(text, ContainsSubstring("exampleFunction"));
    CHECK_THAT(text, ContainsSubstring("example.cpp:42"));
}

TEST_CASE("Exception format renders thread roles and system errors", "[logging][exception]")
{
    {
        Exception::EventArgs details;
        details.description  = "no thread";
        details.threadId     = 0;
        const auto text      = FormatException(details);
        CHECK_THAT(text, ContainsSubstring("unavailable (unknown)"));
    }
    {
        Exception::EventArgs details;
        details.description  = "main thread";
        details.threadId     = 4242;
        details.threadRole   = Exception::ThreadRole::Main;
        CHECK_THAT(FormatException(details), ContainsSubstring("4242 (main)"));
        details.threadRole = Exception::ThreadRole::Worker;
        CHECK_THAT(FormatException(details), ContainsSubstring("4242 (worker)"));
    }
    {
        Exception::EventArgs details;
        details.description        = "system failure";
        details.errorCode          = Exception::ErrorCode::SystemError;
        details.systemError        = std::error_code(ENOENT, std::generic_category());
        details.systemErrorMessage = "No such file or directory";
        details.threadId           = 7;
        const auto text            = FormatException(details);
        CHECK_THAT(text, ContainsSubstring("System error generic:2"));
        CHECK_THAT(text, ContainsSubstring("No such file or directory"));
    }
}

namespace
{
    void ThrowNestedChain(int depth)
    {
        if (depth == 0)
            throw std::runtime_error("level0");
        try
        {
            ThrowNestedChain(depth - 1);
        }
        catch (...)
        {
            std::throw_with_nested(std::runtime_error("level" + std::to_string(depth)));
        }
    }
    std::exception_ptr CaptureNestedChain(int depth)
    {
        try
        {
            ThrowNestedChain(depth);
        }
        catch (...)
        {
            return std::current_exception();
        }
        return nullptr;
    }
}  // namespace

TEST_CASE("Exception format renders standard, system, nested and unknown causes", "[logging][exception]")
{
    {
        ExceptionFormatting::Report report;
        report.Chain(nullptr);
        CHECK(report.Take() == "Termination without an active exception\n");
    }
    {
        std::exception_ptr captured;
        try { throw std::runtime_error("boom"); }
        catch (...) { captured = std::current_exception(); }
        const auto text = FormatException(captured);
        CHECK_THAT(text, ContainsSubstring("Standard exception: boom"));
    }
    {
        std::exception_ptr captured;
        try { throw std::system_error(std::error_code(EACCES, std::generic_category()), "denied"); }
        catch (...) { captured = std::current_exception(); }
        const auto text = FormatException(captured);
        CHECK_THAT(text, ContainsSubstring("Standard exception: denied"));
        CHECK_THAT(text, ContainsSubstring("System error generic:13"));
    }
// clang-cl mishandles dynamic_cast to std::nested_exception (bogus result or crash in the formatter).
#if !(defined(__clang__) && defined(_MSC_VER))
    {
        const auto text = FormatException(CaptureNestedChain(2));
        CHECK_THAT(text, ContainsSubstring("Standard exception: level2"));
        CHECK_THAT(text, ContainsSubstring("Caused by:"));
        CHECK_THAT(text, ContainsSubstring("Standard exception: level0"));
    }
    {
        std::exception_ptr captured;
        try { std::throw_with_nested(42); }
        catch (...) { captured = std::current_exception(); }
        CHECK_THAT(FormatException(captured), ContainsSubstring("Unknown/non-standard exception"));
    }
#endif
    {
        std::exception_ptr captured;
        try { throw 42; }
        catch (...) { captured = std::current_exception(); }
        CHECK_THAT(FormatException(captured), ContainsSubstring("Unknown/non-standard exception"));
    }
    {
        std::exception_ptr captured;
        try
        {
            try { throw std::runtime_error("inner root"); }
            catch (...) { Exception::Rethrow(Exception::ErrorCode::RuntimeError, "outer wrap"); }
        }
        catch (...) { captured = std::current_exception(); }
        const auto text = FormatException(captured);
        CHECK_THAT(text, ContainsSubstring("outer wrap"));
        CHECK_THAT(text, ContainsSubstring("Caused by:"));
        CHECK_THAT(text, ContainsSubstring("Standard exception: inner root"));
    }
#if !(defined(__clang__) && defined(_MSC_VER))
    {
        const auto text = FormatException(CaptureNestedChain(20));
        CHECK_THAT(text, ContainsSubstring("[cause depth limit reached]"));
    }
#endif
}

TEST_CASE("Nested exception dispatch returns without recursing", "[logging][exception]")
{
    unsigned observed = 0;
    auto subscription = Exception::OnException.Subscribe(
        [&](const auto& args)
        {
            ++observed;
            Exception::OnException.Raise(args);
        });
    Exception::OnException.Raise(Exception::EventArgs{.description = "direct"});
    subscription.Unsubscribe();
    CHECK(observed == 1);
}

TEST_CASE("Exception::Rethrow without an active exception reports invalid state", "[logging][exception]")
{
    try
    {
        Exception::Rethrow(Exception::ErrorCode::RuntimeError, "no active exception");
        FAIL("Rethrow returned");
    }
    catch (const Exception& error)
    {
        CHECK_THAT(std::string(error.what()), ContainsSubstring("requires an active exception"));
    }
}

// clang-cl returns a bogus dynamic_cast for nested_exception wrapped LLUtils exceptions.
#if !(defined(__clang__) && defined(_MSC_VER))
TEST_CASE("Exception format follows nested_exception wrapped LLUtils exceptions", "[logging][exception]")
{
    std::exception_ptr captured;
    try
    {
        throw LL_EXCEPTION_DONT_THROW(Exception::ErrorCode::RuntimeError, "inner llutils");
    }
    catch (...)
    {
        try
        {
            std::throw_with_nested(LL_EXCEPTION_DONT_THROW(Exception::ErrorCode::RuntimeError, "outer llutils"));
        }
        catch (...)
        {
            captured = std::current_exception();
        }
    }
    const auto text = FormatException(captured);
    CHECK_THAT(text, ContainsSubstring("outer llutils"));
    CHECK_THAT(text, ContainsSubstring("Caused by:"));
    CHECK_THAT(text, ContainsSubstring("inner llutils"));
}
#endif

#if LLUTILS_PLATFORM == LLUTILS_PLATFORM_LINUX
TEST_CASE("Exception construction survives system message and stack allocation failures", "[logging][exception][alloc]")
{
    bool messageFailed = false;
    bool stackFailed   = false;
    for (long attempt = 0; attempt < 600 && !(messageFailed && stackFailed); ++attempt)
    {
        try
        {
            AllocationFailureScope scope(attempt);
            const auto exception = Exception::FromSystemError(
                std::error_code(ENOENT, std::generic_category()), "missing file");
            if (exception.GetDetails().systemErrorMessage.empty())
                messageFailed = true;
            if (exception.GetDetails().stackTrace.empty())
                stackFailed = true;
        }
        catch (const std::bad_alloc&)
        {
        }
    }
    CHECK(messageFailed);
    CHECK(stackFailed);
}

TEST_CASE("Exception dispatch survives listener snapshot allocation failure", "[logging][exception][alloc]")
{
    unsigned observed = 0;
    auto subscription = Exception::OnException.Subscribe([&](const auto&) { ++observed; });
    bool snapshotFailed = false;
    for (long attempt = 0; attempt < 600 && !snapshotFailed; ++attempt)
    {
        observed         = 0;
        bool constructed = false;
        try
        {
            AllocationFailureScope scope(attempt);
            LL_EXCEPTION_DONT_THROW(Exception::ErrorCode::RuntimeError, "snapshot failure probe");
            constructed = true;
        }
        catch (const std::bad_alloc&)
        {
        }
        if (constructed && observed == 0)
            snapshotFailed = true;
    }
    subscription.Unsubscribe();
    CHECK(snapshotFailed);
}
#endif
