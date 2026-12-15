#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <LLUtils/Logging/LogPattern.h>
#include <LLUtils/Logging/Logger.h>
#include "../Support/AllocFailure.h"
#include "../Support/LoggingFixtures.h"
#include "../Support/TempFolder.h"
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

LLUtils::LogCategory OtherLoggingCategory();
void LogFromOtherTranslationUnit();

struct RecursiveFormat
{
    LLUtils::LogCategory category;
    unsigned* arguments;
};
template <>
struct std::formatter<RecursiveFormat> : std::formatter<std::string_view>
{
    auto format(const RecursiveFormat& value, std::format_context& context) const
    {
        LL_LOG(value.category, LLUtils::LogLevel::Info, "nested {}", ++*value.arguments);
        return std::formatter<std::string_view>::format("formatted", context);
    }
};

namespace
{
    using namespace LLUtils;
    using namespace LLUtils::TestSupport;
    using namespace std::chrono_literals;
    using Catch::Matchers::ContainsSubstring;
}  // namespace

TEST_CASE("Logging categories and runtime are shared across translation units", "[logging]")
{
    Runtime run;
    run.Start();
    CHECK(OtherLoggingCategory().Identity() == run.category.Identity());
    CHECK(Logger::FindCategory("Test.Logging").Identity() == run.category.Identity());
    CHECK(Logger::RegisterCategory("test.logging").Identity() != run.category.Identity());
    LogFromOtherTranslationUnit();
    REQUIRE(Logger::Flush() == LogResult::Success);
    REQUIRE(run.sink->Read().size() == 1);
    CHECK(run.sink->Read()[0].record.sequence == 1);
    CHECK(run.sink->Read()[0].text == "other translation unit");
    CHECK(Logger::Shutdown() == LogResult::Success);
    run.Start();
    LL_LOG(run.category, LogLevel::Info, "restart");
    REQUIRE(Logger::Flush() == LogResult::Success);
    CHECK(run.sink->Read().back().record.sequence == 1);
}

TEST_CASE("Filtering and repetition skip message arguments and reset per session", "[logging]")
{
    Runtime run;
    run.Start();
    unsigned arguments = 0;
    LL_LOG(run.category, LogLevel::Debug, "{}", ++arguments);
    CHECK(arguments == 0);
    for (unsigned i = 0; i < 8; ++i)
        CountLimited(run.category, arguments);
    TimeLimited(run.category, arguments);
    TimeLimited(run.category, arguments);
    CHECK(arguments == 4);
    REQUIRE(Logger::Flush() == LogResult::Success);
    auto output = run.sink->Read();
    REQUIRE(output.size() == 4);
    CHECK(output[1].record.skipped == 2);
    CHECK_THAT(output[1].text, ContainsSubstring("skipped 2 calls"));
    CHECK(Logger::SetCategoryMinimumLevel(run.category, LogLevel::Off) == LogResult::Success);
    LL_LOG(run.category, LogLevel::Critical, "{}", ++arguments);
    CHECK(arguments == 4);
    CHECK(Logger::Shutdown() == LogResult::Success);
    run.Start();
    CountLimited(run.category, arguments);
    TimeLimited(run.category, arguments);
    CHECK(arguments == 6);
}

TEST_CASE("Logging validates formats before publication and inserts messages as data", "[logging]")
{
    Runtime run;
    run.options.format.pattern = "{{{loglevel:*>8}}}{message}";
    run.Start();
    CHECK(Logger::SetFormat({.pattern = "{unknown}"}) == LogResult::InvalidConfiguration);
    CHECK(Logger::SetFormat({.pattern = "{message:1025}"}) == LogResult::InvalidConfiguration);
    CHECK(Logger::SetFormat({.pattern = "{message:{line}}"}) == LogResult::InvalidConfiguration);
    CHECK(Logger::SetFormat({.pattern = "{time:%Q}"}) == LogResult::InvalidConfiguration);
    LL_LOG(run.category, LogLevel::Info, "{}", "{not a field}");
    REQUIRE(Logger::Flush() == LogResult::Success);
    CHECK(run.sink->Read()[0].text == "{****Info}{not a field}");
    CHECK(Logger::SetFormat({.pattern = "{date:%Y-%m-%d} {time:%H:%M:%S} {threadid} {file}:{line} {operationid}"}) ==
          LogResult::Success);
    {
        OperationScope scope(OperationId::Create());
        LL_LOG(run.category, LogLevel::Info, "calendar");
    }
    REQUIRE(Logger::Flush() == LogResult::Success);
    const auto record = run.sink->Read().back().record;
    CHECK(record.captured == LogFields::All);
    CHECK(record.threadId == PlatformUtility::GetCurrentThreadId());
    CHECK(record.source.line() != 0);
    CHECK(record.operationId.value != 0);
}

TEST_CASE("Raw sinks declare metadata and do not trigger text rendering", "[logging]")
{
    Runtime run;
    run.sink->text             = false;
    run.sink->fields           = LogFields::Operation;
    run.options.format.pattern = "{date}{threadid}{file}";
    run.Start();
    const auto id = OperationId::Create();
    {
        OperationScope scope(id);
        LL_LOG(run.category, LogLevel::Info, "raw");
    }
    REQUIRE(Logger::Flush() == LogResult::Success);
    const auto output = run.sink->Read()[0];
    CHECK(output.text.empty());
    CHECK(output.record.captured == LogFields::Operation);
    CHECK(output.record.operationId == id);
    CHECK(output.record.threadId == 0);
}

TEST_CASE("Reentry bypasses message arguments and rejects writer waits", "[logging]")
{
    Runtime run;
    std::atomic<unsigned> nested{0};
    std::atomic<LogResult> flush{LogResult::Success}, shutdown{LogResult::Success};
    run.sink->onWrite = [&]
    {
        LL_LOG(run.category, LogLevel::Info, "nested {}", ++nested);
        flush    = Logger::Flush();
        shutdown = Logger::Shutdown();
    };
    run.Start();
    CHECK(Logger::Log(run.category, LogLevel::Info,
                      [&]
                      {
                          LL_LOG(run.category, LogLevel::Info, "nested {}", ++nested);
                          return std::string("outer");
                      }) == LogResult::Success);
    REQUIRE(Logger::Flush() == LogResult::Success);
    CHECK(nested == 0);
    CHECK(flush == LogResult::Reentrant);
    CHECK(shutdown == LogResult::Reentrant);
    CHECK(run.sink->Read().size() == 1);
}

TEST_CASE("Failed destinations do not prevent delivery to healthy destinations", "[logging]")
{
    Runtime run;
    auto failing       = std::make_shared<CaptureSink>();
    failing->failWrite = true;
    run.options.sinks.push_back({failing});
    run.Start();
    LL_LOG(run.category, LogLevel::Info, "first");
    CHECK(Logger::Flush() == LogResult::OutputFailure);
    LL_LOG(run.category, LogLevel::Info, "second");
    CHECK(Logger::Flush() == LogResult::OutputFailure);
    CHECK(failing->Read().size() == 1);
    CHECK(run.sink->Read().size() == 2);
}

TEST_CASE("Formatting failure releases the emitter and does not prevent later logging", "[logging]")
{
    Runtime run;
    run.Start();
    CHECK(Logger::Log(run.category, LogLevel::Info, []() -> std::string { throw std::bad_alloc(); }) ==
          LogResult::OutputFailure);
    LL_LOG(run.category, LogLevel::Info, "after failure");
    CHECK(Logger::Shutdown() == LogResult::Success);  // Failure released the local producer registration.
    CHECK(run.sink->Read().size() == 1);
    unsigned evaluated = 0;
    CHECK(Logger::Log(run.category, LogLevel::Info,
                      [&]
                      {
                          ++evaluated;
                          return std::string("inactive");
                      }) == LogResult::Inactive);
    CHECK(evaluated == 0);
}

TEST_CASE("Macro preparation failures do not escape or evaluate message arguments", "[logging]")
{
    Runtime run;
    run.Start();
    unsigned arguments  = 0;
    const auto category = []() -> LogCategory { throw std::bad_alloc(); };
    CHECK_NOTHROW([&] { LL_LOG(category(), LogLevel::Info, "{}", ++arguments); }());
    CHECK_NOTHROW([&] { LL_LOG_EVERY_N(category(), LogLevel::Info, 2, "{}", ++arguments); }());
    CHECK(arguments == 0);
    LL_LOG(run.category, LogLevel::Info, "still working");
    REQUIRE(Logger::Flush() == LogResult::Success);
    CHECK(run.sink->Read().size() == 1);
}

TEST_CASE("Custom formatter reentry skips nested message expressions", "[logging]")
{
    Runtime run;
    run.Start();
    unsigned arguments = 0;
    LL_LOG(run.category, LogLevel::Info, "{}", RecursiveFormat{run.category, &arguments});
    REQUIRE(Logger::Flush() == LogResult::Success);
    CHECK(arguments == 0);
    REQUIRE(run.sink->Read().size() == 1);
    CHECK(run.sink->Read()[0].record.message == "formatted");
}

TEST_CASE("Sink metadata requirements reject unsupported flag bits", "[logging][configuration]")
{
    for (const auto bits : {std::uint32_t{16}, std::uint32_t{1} << 31})
    {
        LoggerOptions options;
        auto sink    = std::make_shared<CaptureSink>();
        sink->fields = static_cast<LogFields>(bits);
        options.sinks.push_back({sink});
        CHECK(Logger::Initialize(std::move(options)) == LogResult::InvalidConfiguration);
        CHECK_FALSE(Logger::IsActive());
    }
}

TEST_CASE("Live output combines the effective category minimum with each sink minimum", "[logging][filter]")
{
    Runtime run;
    auto console                          = std::make_shared<CaptureSink>();
    run.options.globalMinimumLevel        = LogLevel::Info;
    run.options.sinks[0].sinkMinimumLevel = LogLevel::Trace;
    run.options.sinks.push_back({.sink = console, .sinkMinimumLevel = LogLevel::Warning});
    run.Start();
    unsigned evaluated = 0;
    auto expensive     = [&]
    {
        ++evaluated;
        return std::string("filtered");
    };
    CHECK(Logger::Log(run.category, LogLevel::Debug, expensive) == LogResult::Inactive);
    CHECK(evaluated == 0);
    CHECK(Logger::Log(run.category, LogLevel::Info, "info") == LogResult::Success);
    CHECK(Logger::Log(run.category, LogLevel::Warning, "warning") == LogResult::Success);
    REQUIRE(Logger::Flush() == LogResult::Success);
    REQUIRE(run.sink->Read().size() == 2);
    REQUIRE(console->Read().size() == 1);
    CHECK(run.sink->Read()[0].record.level == LogLevel::Info);
    CHECK(console->Read()[0].record.level == LogLevel::Warning);

    // Category Debug replaces the global default, even after that default becomes Critical.
    REQUIRE(Logger::SetCategoryMinimumLevel(run.category, LogLevel::Debug) == LogResult::Success);
    REQUIRE(Logger::SetGlobalMinimumLevel(LogLevel::Critical) == LogResult::Success);
    CHECK(Logger::Log(run.category, LogLevel::Debug, "category debug") == LogResult::Success);
    REQUIRE(Logger::Flush() == LogResult::Success);
    CHECK(run.sink->Read().size() == 3);
    CHECK(console->Read().size() == 1);

    // The category override never bypasses an output destination's own threshold.
    REQUIRE(Logger::SetSinkMinimumLevel(1, LogLevel::Error) == LogResult::Success);
    CHECK(Logger::Log(run.category, LogLevel::Warning, "file only") == LogResult::Success);
    REQUIRE(Logger::Flush() == LogResult::Success);
    CHECK(run.sink->Read().size() == 4);
    CHECK(console->Read().size() == 1);

    REQUIRE(Logger::SetCategoryMinimumLevel(run.category, std::nullopt) == LogResult::Success);
    CHECK(Logger::Log(run.category, LogLevel::Error, expensive) == LogResult::Inactive);
    CHECK(evaluated == 0);
    CHECK(Logger::Log(run.category, LogLevel::Critical, "both outputs") == LogResult::Success);
    REQUIRE(Logger::Flush() == LogResult::Success);
    CHECK(run.sink->Read().size() == 5);
    CHECK(console->Read().size() == 2);
}

TEST_CASE("LogTextFormat default equality covers every field", "[logging][configuration]")
{
    const LogTextFormat defaults;
    CHECK(defaults == LogTextFormat{});
    LogTextFormat changed = defaults;
    changed.utc = !changed.utc;
    CHECK_FALSE(defaults == changed);
    changed       = defaults;
    changed.pattern = "other";
    CHECK_FALSE(defaults == changed);
}

TEST_CASE("Log pattern validation rejects malformed layouts", "[logging][configuration]")
{
    using LoggingDetail::Pattern;
    LogTextFormat precision;
    precision.timestampPrecision = static_cast<LogTimestampPrecision>(99);
    CHECK_THROWS_AS(Pattern(precision), std::invalid_argument);

    LogTextFormat unclosed;
    unclosed.pattern = "{message";
    CHECK_THROWS_AS(Pattern(unclosed), std::invalid_argument);

    LogTextFormat unmatched;
    unmatched.pattern = "a}b";
    CHECK_THROWS_AS(Pattern(unmatched), std::invalid_argument);
}

TEST_CASE("Log pattern renders every field and a trailing literal", "[logging][configuration]")
{
    Runtime run;
    run.options.format.pattern =
        "{module}|{loglevel}|{threadid}|{file}|{line}|{function}|{operationid}|{sequence}|{message}tail";
    run.Start();
    CHECK(Logger::Log(run.category, LogLevel::Info, "hello") == LogResult::Success);
    REQUIRE(Logger::Flush() == LogResult::Success);
    const auto output = run.sink->Read();
    REQUIRE(output.size() == 1);
    const auto& text = output[0].text;
    CHECK_THAT(text, ContainsSubstring("Test.Logging|Info|"));
    CHECK_THAT(text, ContainsSubstring("TestLoggingCore.cpp|"));
    CHECK(text.ends_with("hellotail"));
    const auto fields = LoggingDetail::Pattern(run.options.format).Fields();
    CHECK(fields.test(LogFields::Thread));
    CHECK(fields.test(LogFields::Source));
}

TEST_CASE("Logger Initialize rejects invalid configurations", "[logging][configuration]")
{
    (void) Logger::Shutdown();
    const auto invalid = static_cast<LogLevel>(99);
    const std::vector<LoggerOptions> cases = [&] {
        LoggerOptions base;
        base.sinks.push_back({std::make_shared<CaptureSink>()});
        std::vector<LoggerOptions> all;
        LoggerOptions option = base;
        option.queueRecords    = 0;
        all.push_back(option);
        option = base;
        option.messageBytes    = 0;
        all.push_back(option);
        option = base;
        option.flushInterval   = std::chrono::steady_clock::duration{};
        all.push_back(option);
        option = base;
        option.globalMinimumLevel = invalid;
        all.push_back(option);
        option = base;
        option.flushSeverity = invalid;
        all.push_back(option);
        option = base;
        option.history.historyMinimumLevel = invalid;
        all.push_back(option);
        option = base;
        option.history.enabled = true;
        option.history.records = 0;
        all.push_back(option);
        option = base;
        option.history.enabled = true;
        option.history.bytes   = 0;
        all.push_back(option);
        return all;
    }();
    for (auto& options : cases)
        CHECK(Logger::Initialize(std::move(options)) == LogResult::InvalidConfiguration);
    CHECK_FALSE(Logger::IsActive());
}

TEST_CASE("Logger Initialize reports malformed default and sink patterns", "[logging][configuration]")
{
    (void) Logger::Shutdown();
    LoggerOptions badDefault;
    badDefault.format.pattern = "{message";
    badDefault.sinks.push_back({std::make_shared<CaptureSink>()});
    CHECK(Logger::Initialize(std::move(badDefault)) == LogResult::InvalidConfiguration);
    CHECK_FALSE(Logger::IsActive());

    LoggerOptions badSink;
    LogSinkOptions sinkOptions;
    sinkOptions.sink           = std::make_shared<CaptureSink>();
    sinkOptions.format         = LogTextFormat{.pattern = "{message"};
    badSink.sinks.push_back(std::move(sinkOptions));
    CHECK(Logger::Initialize(std::move(badSink)) == LogResult::InvalidConfiguration);
    CHECK_FALSE(Logger::IsActive());
}

TEST_CASE("Logger Initialize while active is rejected", "[logging][configuration]")
{
    Runtime run;
    run.Start();
    LoggerOptions again;
    again.sinks.push_back({std::make_shared<CaptureSink>()});
    CHECK(Logger::Initialize(std::move(again)) == LogResult::InvalidConfiguration);
    CHECK(Logger::IsActive());
}

TEST_CASE("Logger controls report inactive without a session", "[logging][configuration]")
{
    (void) Logger::Shutdown();
    CHECK(Logger::Shutdown() == LogResult::Inactive);
    CHECK(Logger::Flush() == LogResult::Inactive);
    CHECK(Logger::SetGlobalMinimumLevel(LogLevel::Info) == LogResult::Inactive);
    CHECK(Logger::SetFormat(LogTextFormat{}) == LogResult::Inactive);
}

TEST_CASE("Logger setters reject invalid levels and categories", "[logging][configuration]")
{
    Runtime run;
    run.Start();
    const auto invalid = static_cast<LogLevel>(99);
    CHECK(Logger::SetGlobalMinimumLevel(invalid) == LogResult::InvalidConfiguration);
    CHECK(Logger::SetCategoryMinimumLevel(LogCategory{}, LogLevel::Info) == LogResult::InvalidConfiguration);
    CHECK(Logger::SetCategoryMinimumLevel(run.category, invalid) == LogResult::InvalidConfiguration);
    CHECK(Logger::SetSinkMinimumLevel(0, invalid) == LogResult::InvalidConfiguration);
}

TEST_CASE("Logger Log rejects empty categories and off or invalid levels", "[logging][configuration]")
{
    Runtime run;
    run.Start();
    CHECK(Logger::Log(LogCategory{}, LogLevel::Info, "no category") == LogResult::Inactive);
    CHECK(Logger::Log(run.category, LogLevel::Off, "off") == LogResult::Inactive);
    CHECK(Logger::Log(run.category, static_cast<LogLevel>(99), "invalid") == LogResult::Inactive);
}

TEST_CASE("Logger SetFormat reuses a sink pattern and compiles novel formats", "[logging][configuration]")
{
    auto first  = std::make_shared<CaptureSink>();
    auto second = std::make_shared<CaptureSink>();
    LoggerOptions options;
    options.format.pattern = "{message}";
    LogSinkOptions secondOptions;
    secondOptions.sink   = second;
    secondOptions.format = LogTextFormat{.pattern = "{message}!"};
    options.sinks.push_back({first});
    options.sinks.push_back(std::move(secondOptions));
    REQUIRE(Logger::Initialize(std::move(options)) == LogResult::Success);
    const auto reused = Logger::SetFormat(LogTextFormat{.pattern = "{message}!"}, 1);
    const auto novel  = Logger::SetFormat(LogTextFormat{.pattern = "{message}?"}, 1);
    const auto shut   = Logger::Shutdown();
    CHECK(reused == LogResult::Success);
    CHECK(novel == LogResult::Success);
    CHECK(shut == LogResult::Success);
}

TEST_CASE("Logger sink format equal to the default reuses the default pattern", "[logging][configuration]")
{
    auto sink = std::make_shared<CaptureSink>();
    LoggerOptions options;
    LogSinkOptions sinkOptions;
    sinkOptions.sink   = sink;
    sinkOptions.format = LogTextFormat{};
    options.sinks.push_back(std::move(sinkOptions));
    const auto category = Logger::RegisterCategory("Test.DefaultPattern");
    REQUIRE(Logger::Initialize(std::move(options)) == LogResult::Success);
    CHECK(Logger::Log(category, LogLevel::Info, "plain") == LogResult::Success);
    const auto shut = Logger::Shutdown();
    CHECK(sink->Read().size() == 1);
    CHECK(shut == LogResult::Success);
}

namespace
{
    class ThrowingSink final : public LogSink
    {
      public:
        bool throwWrite = false;
        bool throwFlush = false;
        unsigned writes = 0;
        bool NeedsText() const noexcept override { return false; }
        LogFieldFlags RequiredFields() const noexcept override { return {}; }
        bool Write(const LogDelivery&) override
        {
            ++writes;
            if (throwWrite)
                throw std::runtime_error("write boom");
            return true;
        }
        bool Flush() override
        {
            if (throwFlush)
                throw std::runtime_error("flush boom");
            return true;
        }
    };
}  // namespace

TEST_CASE("Throwing sink write disables only that destination", "[logging]")
{
    auto throwing = std::make_shared<ThrowingSink>();
    throwing->throwWrite = true;
    auto healthy = std::make_shared<CaptureSink>();
    LoggerOptions options;
    options.format.pattern = "{message}";
    options.flushInterval  = 1h;
    options.sinks.push_back({throwing});
    options.sinks.push_back({healthy});
    const auto category = Logger::RegisterCategory("Test.ThrowingWrite");
    REQUIRE(Logger::Initialize(std::move(options)) == LogResult::Success);
    CHECK(Logger::Log(category, LogLevel::Info, "first") == LogResult::Success);
    const auto flushed = Logger::Flush();
    CHECK(Logger::Log(category, LogLevel::Info, "second") == LogResult::Success);
    const auto secondFlush = Logger::Flush();
    const auto shut        = Logger::Shutdown();
    CHECK(flushed == LogResult::OutputFailure);
    CHECK(secondFlush == LogResult::OutputFailure);
    CHECK(shut == LogResult::OutputFailure);
    CHECK(throwing->writes == 1);
    CHECK(healthy->Read().size() == 2);
}

TEST_CASE("Throwing sink flush disables only that destination", "[logging]")
{
    auto throwing = std::make_shared<ThrowingSink>();
    throwing->throwFlush = true;
    auto healthy = std::make_shared<CaptureSink>();
    LoggerOptions options;
    options.format.pattern = "{message}";
    options.flushInterval  = 1h;
    options.sinks.push_back({throwing});
    options.sinks.push_back({healthy});
    const auto category = Logger::RegisterCategory("Test.ThrowingFlush");
    REQUIRE(Logger::Initialize(std::move(options)) == LogResult::Success);
    CHECK(Logger::Log(category, LogLevel::Info, "first") == LogResult::Success);
    const auto flushed = Logger::Flush();
    CHECK(Logger::Log(category, LogLevel::Info, "second") == LogResult::Success);
    const auto secondFlush = Logger::Flush();
    const auto shut        = Logger::Shutdown();
    CHECK(flushed == LogResult::OutputFailure);
    CHECK(secondFlush == LogResult::OutputFailure);
    CHECK(shut == LogResult::OutputFailure);
    CHECK(throwing->writes == 1);
    CHECK(healthy->Read().size() == 2);
}

TEST_CASE("Reentrant logger calls from a sink callback are rejected", "[logging]")
{
    Runtime run;
    struct Results
    {
        LogResult logView    = LogResult::Success;
        LogResult logFactory = LogResult::Success;
        LogResult initialize = LogResult::Success;
        LogResult shutdown   = LogResult::Success;
        LogResult update     = LogResult::Success;
        bool called          = false;
    };
    Results results;
    run.sink->onWrite = [&] {
        results.called     = true;
        results.logView    = Logger::Log(run.category, LogLevel::Info, std::string_view("nested view"));
        results.logFactory = Logger::Log(run.category, LogLevel::Info, [] { return std::string("nested factory"); });
        results.initialize = Logger::Initialize(LoggerOptions{});
        results.shutdown   = Logger::Shutdown();
        results.update     = Logger::SetGlobalMinimumLevel(LogLevel::Debug);
        LL_EXCEPTION_DONT_THROW(Exception::ErrorCode::RuntimeError, "nested exception");
    };
    run.Start();
    CHECK(Logger::Log(run.category, LogLevel::Info, "trigger") == LogResult::Success);
    REQUIRE(Logger::Flush() == LogResult::Success);
    CHECK(results.called);
    CHECK(results.logView == LogResult::Reentrant);
    CHECK(results.logFactory == LogResult::Reentrant);
    CHECK(results.initialize == LogResult::Reentrant);
    CHECK(results.shutdown == LogResult::Reentrant);
    CHECK(results.update == LogResult::Reentrant);
}

#if LLUTILS_PLATFORM == LLUTILS_PLATFORM_LINUX
TEST_CASE("Logger flush survives control allocation failure", "[logging][alloc]")
{
    auto sink = std::make_shared<ThrowingSink>();
    LoggerOptions options;
    options.format.pattern = "{message}";
    options.flushInterval  = 1h;
    options.sinks.push_back({sink});
    const auto category = Logger::RegisterCategory("Test.ControlAlloc");
    REQUIRE(Logger::Initialize(std::move(options)) == LogResult::Success);
    CHECK(Logger::Log(category, LogLevel::Info, "first") == LogResult::Success);
    bool failed = false;
    for (long attempt = 0; attempt < 100 && !failed; ++attempt)
    {
        AllocationFailureScope scope(attempt);
        if (Logger::Flush() == LogResult::OutputFailure)
            failed = true;
    }
    CHECK(failed);
    CHECK(Logger::Flush() == LogResult::Success);
    CHECK(Logger::Shutdown() == LogResult::Success);
}

TEST_CASE("Logger writer survives history retention allocation failure", "[logging][alloc]")
{
    auto sink = std::make_shared<ThrowingSink>();
    LoggerOptions options;
    options.format.pattern              = "{message}";
    options.flushInterval               = 1h;
    options.history.enabled             = true;
    options.history.records             = 128;
    options.history.bytes               = 1 << 20;
    options.history.historyMinimumLevel = LogLevel::Trace;
    options.sinks.push_back({sink});
    const auto category = Logger::RegisterCategory("Test.WriterAllocLongCategoryName");
    REQUIRE(Logger::Initialize(std::move(options)) == LogResult::Success);
    // Warm up writer-thread lazy allocations so they cannot consume the injected failure.
    for (int warmup = 0; warmup < 4; ++warmup)
    {
        (void) Logger::Log(category, LogLevel::Info, "x");
        (void) Logger::Flush();
    }
    bool writerFailed = false;
    for (long round = 0; round < 5 && !writerFailed; ++round)
    {
        for (long attempt = 0; attempt < 120 && !writerFailed; ++attempt)
        {
            LogResult flushed = LogResult::Success;
            {
                AllocationFailureScope scope(attempt);
                if (Logger::Log(category, LogLevel::Info, "x") == LogResult::Success)
                    flushed = Logger::Flush();
            }
            if (flushed == LogResult::OutputFailure && Logger::Flush() == LogResult::OutputFailure)
                writerFailed = true;
        }
    }
    CHECK(writerFailed);
    (void) Logger::Shutdown();
}
#endif
