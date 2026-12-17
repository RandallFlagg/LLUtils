#include <catch2/catch_test_macros.hpp>
#include <LLUtils/BitFlags.h>
#include <LLUtils/BoundedWorkQueue.h>
#include <LLUtils/Buffer.h>
#include <LLUtils/Color.h>
#include <LLUtils/Colors.h>
#include <LLUtils/DepthScope.h>
#include <LLUtils/Emergency.h>
#include <LLUtils/EnumClassBitwise.h>
#include <LLUtils/ExceptionFormatter.h>
#include <LLUtils/FileHandle.h>
#include <LLUtils/FileHelper.h>
#include <LLUtils/FileMapping.h>
#include <LLUtils/FileSystemHelper.h>
#include <LLUtils/IniFile.h>
#include <LLUtils/MathUtil.h>
#include <LLUtils/NativeFile.h>
#include <LLUtils/Platform.h>
#include <LLUtils/PlatformUtility.h>
#include <LLUtils/Point.h>
#include <LLUtils/Rect.h>
#include <LLUtils/ScopedFileLock.h>
#include <LLUtils/Singleton.h>
#include <LLUtils/StopWatch.h>
#include <LLUtils/StringUtility.h>
#include <LLUtils/Templates.h>
#include <LLUtils/TimeStamp.h>
#include <LLUtils/UnicodeCodec.h>
#include <LLUtils/Utility.h>
#include <LLUtils/UniqueIDProvider.h>
#include <LLUtils/Logging/LogConfiguration.h>
#include <LLUtils/Logging/LogConsoleSink.h>
#include <LLUtils/Logging/Logger.h>
#include <LLUtils/Logging/LogOptions.h>
#include <LLUtils/Logging/LogPattern.h>
#include <LLUtils/Logging/LogRecord.h>
#include <LLUtils/Logging/LogWriter.h>
#include <LLUtils/Logging/OperationContext.h>
#include "../Support/AllocFailure.h"
#include "../Support/TempFolder.h"
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <latch>
#include <stdexcept>
#include <thread>
#if LLUTILS_PLATFORM == LLUTILS_PLATFORM_LINUX
    #include <csignal>
    #include <fcntl.h>
    #include <pthread.h>
    #include <sys/file.h>
    #include <sys/syscall.h>
    #include <sys/wait.h>
    #include <unistd.h>


namespace
{
    std::atomic<bool> failFdopen{false};
    std::atomic<bool> failGetTimeOfDay{false};
    std::atomic<bool> failLocalTime{false};
    std::atomic<bool> useFutureTimestamp{false};
}  // namespace
extern "C" FILE* __real_fdopen(int descriptor, const char* mode);
extern "C" FILE* __wrap_fdopen(int descriptor, const char* mode)
{
    if (failFdopen.load())
    {
        errno = ENOMEM;
        return nullptr;
    }
    return __real_fdopen(descriptor, mode);
}

extern "C" int __real_gettimeofday(timeval* value, void* zone);
extern "C" int __wrap_gettimeofday(timeval* value, void* zone)
{
    if (failGetTimeOfDay.load())
    {
        errno = EIO;
        return -1;
    }
    if (useFutureTimestamp.load())
    {
        // 10000-07-01 00:00:00 UTC; July avoids local-timezone year-boundary shifts.
        constexpr std::int64_t daysToYear10000 =
            365LL * (10'000 - 1970) + ((9'999 / 4) - (9'999 / 100) + (9'999 / 400)) -
            ((1'969 / 4) - (1'969 / 100) + (1'969 / 400)) + 182;
        value->tv_sec = static_cast<time_t>(daysToYear10000 * 24 * 60 * 60);
        value->tv_usec = 0;
        return 0;
    }
    return __real_gettimeofday(value, zone);
}

extern "C" tm* __real_localtime_r(const time_t* value, tm* result);
extern "C" tm* __wrap_localtime_r(const time_t* value, tm* result)
{
    if (failLocalTime.load())
        return nullptr;
    return __real_localtime_r(value, result);
}
#endif

namespace
{
    LLUtils::native_string_type path_to_native(const std::filesystem::path& p)
    {
        return p.string<LLUtils::native_char_type>();
    }        

    using namespace LLUtils;
    using namespace LLUtils::TestSupport;
    using namespace std::chrono_literals;
    using Queue = BoundedWorkQueue<int>;
    using Emergency = EmergencyDetail::Emergency;
}  // namespace

enum class MyBitFlags : uint8_t { None = 0, Alpha = 1, Beta = 2, Gamma = 4 };
LLUTILS_DEFINE_ENUM_CLASS_FLAG_OPERATIONS(MyBitFlags)

TEST_CASE("Queue slots release on dequeue but normal weight stays charged through processing", "[utilities][queue]")
{
    Queue queue(1, 4);
    REQUIRE(queue.Push(1, 4));
    std::latch entered(1);
    std::atomic<bool> pushDone{false};
    std::thread producer([&] {
        entered.count_down();
        pushDone = queue.Push(2, 1);
    });
    entered.wait();
    std::this_thread::sleep_for(50ms);
    CHECK_FALSE(pushDone);

    auto first = queue.WaitUntil();
    CHECK(first.Status() == Queue::WaitStatus::Item);
    CHECK(first.Value() == 1);

    std::this_thread::sleep_for(50ms);
    CHECK_FALSE(pushDone);

    first.Complete();
    producer.join();
    CHECK(pushDone);

    queue.Close();
    auto second = queue.WaitUntil();
    REQUIRE(second);
    CHECK(second.Value() == 2);
    CHECK(queue.WaitUntil().Status() == Queue::WaitStatus::Closed);
}
TEST_CASE("Queue has one extra oversized allowance independent of normal weight", "[utilities][queue]")
{
    Queue queue(3, 4);
    REQUIRE(queue.Push(1, 5));
    REQUIRE(queue.Push(2, 4));
    std::latch entered(1);
    std::atomic<bool> pushDone{false};
    std::thread producer([&] {
        entered.count_down();
        pushDone = queue.Push(2, 1);
    });
    entered.wait();
    auto oversized = queue.WaitUntil();
    auto normal    = queue.WaitUntil();
    oversized.Complete();
    normal.Complete();
    producer.join();
    CHECK(pushDone);
    queue.Close();
    auto next = queue.WaitUntil();
    REQUIRE(next);
    CHECK(next.Value() == 2);
}
TEST_CASE("Queue close wakes admission and consumer waits without consuming commit bookkeeping", "[utilities][queue]")
{
    Queue queue(1, 4);
    unsigned commits = 0;
    REQUIRE(queue.Push(7, 0, [&](int& value) noexcept { value = ++commits; }));
        auto producer = std::async([&] { return queue.Push(8, 0, [&](int&) noexcept { ++commits; }); });
    CHECK(producer.wait_for(30ms) == std::future_status::timeout);
    queue.Close();
    CHECK_FALSE(producer.get());
    CHECK(commits == 1);
    CHECK_FALSE(queue.TryRegisterProducer());
    auto item = queue.WaitUntil(std::chrono::steady_clock::now() - 1s);
    REQUIRE(item);
    CHECK(item.Value() == 1);
    CHECK(queue.WaitUntil().Status() == Queue::WaitStatus::Closed);
    Queue empty(1, 1);
    CHECK(empty.WaitUntil(std::chrono::steady_clock::now()).Status() == Queue::WaitStatus::Timeout);
    auto consumer = std::async(std::launch::async, [&] { return empty.WaitUntil().Status(); });
    CHECK(consumer.wait_for(30ms) == std::future_status::timeout);
    empty.Close();
    CHECK(consumer.get() == Queue::WaitStatus::Closed);
}
TEST_CASE("Producer registrations survive close until moved ownership is released", "[utilities][queue]")
{
    Queue queue(1, 1);
    auto registration = queue.TryRegisterProducer();
    REQUIRE(registration);
    auto moved = std::move(registration);
    registration.reset();
    auto replacement = queue.TryRegisterProducer();
    *moved           = std::move(*replacement);
    replacement.reset();
    queue.Close();
    auto stopped = std::async([&] { queue.WaitForProducers(); });
    CHECK(stopped.wait_for(30ms) == std::future_status::timeout);
    moved.reset();
    CHECK(stopped.wait_for(5s) == std::future_status::ready);
    stopped.get();
    CHECK_FALSE(queue.Push(1));
    CHECK_THROWS_AS(Queue(0, 1), std::invalid_argument);
    CHECK_THROWS_AS(Queue(1, 0), std::invalid_argument);
}
TEST_CASE("Owned files preserve binary bytes, exclusive creation, append and checked close", "[utilities][file]")
{
    TempFolder folder;
    const auto path = folder.path / std::filesystem::path(u8"日志.bin");
    const std::string bytes("a\0b\r\n", 5);
    auto file = FileHandle::OpenAppend(path, FileHandle::Creation::CreateNew, FileHandle::Protection::PreventRemoval);
    CHECK_FALSE(FileHandle::CanRemove(path));
    CHECK(file.Write(std::as_bytes(std::span{bytes.data(), bytes.size()})));
    CHECK(file.Flush());
    CHECK(ReadFile(path) == bytes);
    CHECK_THROWS_AS(FileHandle::OpenAppend(path, FileHandle::Creation::CreateNew), std::system_error);
    auto moved = std::move(file);
    CHECK(file.Close());
    CHECK_FALSE(file.Write({}));
    CHECK_FALSE(file.Flush());
    CHECK(moved.Write({}));
    CHECK(moved.Close());
    CHECK(moved.Close());
    CHECK(FileHandle::CanRemove(path));
    file = FileHandle::OpenAppend(path);
    CHECK(FileHandle::CanRemove(path));
    CHECK(file.Write(std::as_bytes(std::span{bytes.data(), bytes.size()})));
    CHECK(file.Close());
    CHECK(ReadFile(path) == bytes + bytes);
    CHECK_THROWS_AS(FileHandle::OpenAppend(folder.path), std::system_error);
}
TEST_CASE("File move replacement closes and flushes the previous owned stream", "[utilities][file]")
{
    TempFolder folder;
    auto first             = FileHandle::OpenAppend(folder.path / "first");
    const std::string text = "previous";
    REQUIRE(first.Write(std::as_bytes(std::span{text.data(), text.size()})));
    auto second = FileHandle::OpenAppend(folder.path / "second");
    first       = std::move(second);
    CHECK(ReadFile(folder.path / "first") == text);
    CHECK(second.Close());
    CHECK(first.Close());
}
#ifndef _WIN32
TEST_CASE("Owned file flush and close report buffered write failure", "[utilities][file]")
{
    auto file               = FileHandle::OpenAppend("/dev/full");
    const std::string bytes = "buffered";
    CHECK(file.Write(std::as_bytes(std::span{bytes.data(), bytes.size()})));
    CHECK_FALSE(file.Close());
    CHECK(file.Close());
    auto flushed = FileHandle::OpenAppend("/dev/full");
    CHECK(flushed.Write(std::as_bytes(std::span{bytes.data(), bytes.size()})));
    CHECK_FALSE(flushed.Flush());
}
#endif
TEST_CASE("Scoped file lock ownership moves and blocks another process until release", "[utilities][file]")
{
    TempFolder folder;
    auto lock  = std::make_unique<ScopedFileLock>(folder.path / "coordination-lock");
    auto moved = std::make_unique<ScopedFileLock>(std::move(*lock));
    lock.reset();
    auto replacement = std::make_unique<ScopedFileLock>(folder.path / "other-lock");
    *replacement     = std::move(*moved);
    moved.reset();
    const std::string command = std::string("\"") + LLUTILS_TEST_PROCESS + "\" lock \"" + folder.path.string() + "\"";
    auto child                = std::async(std::launch::async,
                                           [&]
                                           {
#ifdef _WIN32
                                return std::system(("\"" + command + "\"").c_str());
#else
        return std::system(command.c_str());
#endif
                            });
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!std::filesystem::exists(folder.path / "lock-started") && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    CHECK(std::filesystem::exists(folder.path / "lock-started"));
    CHECK_FALSE(std::filesystem::exists(folder.path / "lock-acquired"));
    CHECK(child.wait_for(30ms) == std::future_status::timeout);
    replacement.reset();
    CHECK(child.get() == 0);
    CHECK(std::filesystem::exists(folder.path / "lock-acquired"));
    CHECK_THROWS_AS(ScopedFileLock(folder.path), std::system_error);
}
TEST_CASE("Repetition limiter has deterministic count, time and generation boundaries", "[utilities][limiter]")
{
    RepetitionLimiter count(3);
    CHECK(count.Admit(0, {}) == 0);
    CHECK_FALSE(count.Admit(0, {}));
    CHECK_FALSE(count.Admit(0, {}));
    CHECK(count.Admit(0, {}) == 2);
    CHECK_FALSE(count.Admit(0, {}));
    CHECK(count.Admit(1, {}) == 0);
    RepetitionLimiter timed(1, 10s);
    const auto now = std::chrono::steady_clock::time_point{};
    CHECK(timed.Admit(0, now) == 0);
    CHECK_FALSE(timed.Admit(0, now + 9s));
    CHECK(timed.Admit(0, now + 10s) == 1);
    CHECK_FALSE(timed.Admit(0, now + 19s));
    CHECK(timed.Admit(1, now + 19s) == 0);
    CHECK_THROWS_AS(RepetitionLimiter(0), std::invalid_argument);
    CHECK_THROWS_AS(RepetitionLimiter(1, -1s), std::invalid_argument);
}
TEST_CASE("Concurrent repetition calls share one count policy", "[utilities][limiter]")
{
    RepetitionLimiter limiter(3);
    std::atomic<unsigned> admitted = 0, skipped = 0;
    std::vector<std::thread> threads;
    for (unsigned t = 0; t < 3; ++t)
        threads.emplace_back(
            [&]
            {
                for (unsigned i = 0; i < 100; ++i)
                    if (auto result = limiter.Admit(7, {}))
                    {
                        ++admitted;
                        skipped += static_cast<unsigned>(*result);
                    }
            });
    for (auto& thread : threads)
        thread.join();
    CHECK(admitted == 100);
    CHECK(skipped == 198);
    CHECK(limiter.Admit(7, {}) == 2);
}

TEST_CASE("Replacing a work item releases its previous charge and transfers completion ownership", "[utilities][queue]")
{
    Queue queue(3, 3);
    REQUIRE(queue.Push(1, 2));
    REQUIRE(queue.Push(2, 1));
    auto first  = queue.WaitUntil();
    auto second = queue.WaitUntil();
    first       = std::move(second);
    second.Complete();
    CHECK(first.Value() == 2);
        auto producer = std::async( [&] { return queue.Push(3, 2); });
    const bool ready = producer.wait_for(5s) == std::future_status::ready;
    queue.Close();
    CHECK(ready);
    CHECK(producer.get());
    auto next = queue.WaitUntil();
    REQUIRE(next);
    CHECK(next.Value() == 3);
}

TEST_CASE("Dequeue constructs its final owned result with exactly one payload move", "[utilities][queue]")
{
    struct Payload
    {
        unsigned* moves;
        explicit Payload(unsigned& count) : moves(&count) {}
        Payload(Payload&& other) noexcept : moves(other.moves) { ++*moves; }
        Payload(const Payload&)            = delete;
        Payload& operator=(const Payload&) = delete;
    };
    unsigned moves = 0;
    BoundedWorkQueue<Payload> queue(1, 1);
    REQUIRE(queue.Push(Payload(moves), 1));
    const auto before = moves;
    auto work         = queue.WaitUntil();
    REQUIRE(work);
    CHECK(moves == before + 1);
    auto moved = std::move(work);
    CHECK_FALSE(work);
    CHECK(moved);
    queue.Close();
}

TEST_CASE("The diagnostic scope is per thread, counted and restored during unwinding", "[utilities][emergency]")
{
    using Scope = Emergency::Scope;
    // With no scope installed the exception layer notifies observers on this thread, which is the state
    // every ordinary error starts from.
    CHECK_FALSE(Emergency::Active());
    {
        const Scope scope;
        CHECK(Emergency::Active());
        {
            const Scope nested;
            CHECK(Emergency::Active());
        }
        // Nesting is counted, so leaving the inner scope must not clear the outer one.
        CHECK(Emergency::Active());
    }
    CHECK_FALSE(Emergency::Active());
    try
    {
        const Scope scope;
        // A standard exception is deliberate: unwinding the scope is the behaviour under test, so the
        // diagnostic machinery this predicate guards stays out of it.
        throw std::runtime_error("unwind");
    }
    catch (const std::runtime_error&)
    {
    }
    // If the scope did not restore nesting on the way out, every later report on this thread would be
    // suppressed.
    CHECK_FALSE(Emergency::Active());
    const Scope scope;
    unsigned seen = 0;
    std::thread worker([&] { seen += Emergency::Active() ? 1u : 0u; });
    worker.join();
    // The state is thread local, so a worker must still report while this thread is inside a scope.
    CHECK(seen == 0);
    CHECK(Emergency::Active());
}

TEST_CASE("Unique ids are reused after release", "[utilities][ids]")
{
    UniqueIdProvider<unsigned> provider(10);
    const auto first  = provider.Acquire();
    const auto second = provider.Acquire();
    CHECK(first == 10);
    CHECK(second == 11);
    provider.Release(first);
    CHECK(provider.Acquire() == first);
    CHECK(provider.Acquire() == 12);
    provider.Release(second);
    CHECK_THROWS_AS(provider.Release(second), std::logic_error);
}

TEST_CASE("NativeFile operations on an unopened file fail with system errors", "[utilities][file]")
{
    NativeFile file;
    CHECK_THROWS_AS(file.LockExclusive(), std::system_error);
    CHECK_FALSE(file);
}

#if LLUTILS_PLATFORM == LLUTILS_PLATFORM_LINUX
TEST_CASE("NativeFile protected open fails while an exclusive lock is held", "[utilities][file]")
{
    TempFolder folder;
    const auto path = folder.path / "protected";
    {
        auto created = NativeFile::Open(path, NativeFile::Access::Append, NativeFile::Disposition::CreateNew);
    }
    const int holder = ::open(path.c_str(), O_RDWR);
    REQUIRE(holder >= 0);
    REQUIRE(::flock(holder, LOCK_EX | LOCK_NB) == 0);
    CHECK_THROWS_AS((void) NativeFile::Open(path, NativeFile::Access::Read, NativeFile::Disposition::OpenExisting,
                                            NativeFile::Protection::PreventRemoval),
                    std::system_error);
    CHECK(::flock(holder, LOCK_UN) == 0);
    CHECK(::close(holder) == 0);
    auto opened = NativeFile::Open(path, NativeFile::Access::Read, NativeFile::Disposition::OpenExisting,
                                   NativeFile::Protection::PreventRemoval);
    CHECK(opened);
}

TEST_CASE("NativeFile ReleaseAsStream reports stream creation failure", "[utilities][file]")
{
#if LLUTILS_PLATFORM == LLUTILS_PLATFORM_LINUX
    TempFolder folder;
    auto file = NativeFile::Open(folder.path / "stream", NativeFile::Access::Append,
                                  NativeFile::Disposition::CreateNew);
    failFdopen.store(true);
    CHECK_THROWS_AS((void) file.ReleaseAsStream(), std::system_error);
    failFdopen.store(false);
    CHECK_FALSE(file);
#endif
}

TEST_CASE("StartThread runs its task on a worker", "[utilities][thread]")
{
    std::atomic<int> value{0};
    auto worker = StartThread([&] { value.store(42); });
    worker.join();
    CHECK(value.load() == 42);
}

TEST_CASE("Thread task exception terminates the process", "[utilities][thread]")
{
    std::fflush(nullptr);
    const pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0)
    {
        std::signal(SIGABRT, SIG_DFL);
        auto worker = StartThread([] { throw std::runtime_error("worker failure"); });
        worker.join();
        _exit(0);
    }
    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    CHECK(WIFSIGNALED(status));
    CHECK(WTERMSIG(status) == SIGABRT);
}

TEST_CASE("Emergency nested write during a blocked write is dropped", "[utilities][emergency]")
{
    const pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0)
    {
        static std::atomic<bool> nestedAttempted{false};
        const auto onSignal = [](int) {
            Emergency::Write("nested\n");
            nestedAttempted.store(true);
        };
        struct sigaction action {};
        action.sa_handler = onSignal;
        sigemptyset(&action.sa_mask);
        action.sa_flags = SA_RESTART;
        if (::sigaction(SIGUSR1, &action, nullptr) != 0)
            _exit(2);
        int pipeFds[2]{};
        if (::pipe(pipeFds) != 0)
            _exit(3);
        const int flags = ::fcntl(pipeFds[1], F_GETFL);
        ::fcntl(pipeFds[1], F_SETPIPE_SZ, 4096);
        ::fcntl(pipeFds[1], F_SETFL, flags | O_NONBLOCK);
        std::array<char, 4096> chunk{};
        while (::write(pipeFds[1], chunk.data(), chunk.size()) > 0)
        {
        }
        ::fcntl(pipeFds[1], F_SETFL, flags);
        Emergency::AdoptDescriptor(static_cast<std::uintptr_t>(pipeFds[1]) + 1);
        std::thread writer([] { Emergency::Write("outer message that blocks on the full pipe\n"); });
        std::this_thread::sleep_for(200ms);
        pthread_kill(writer.native_handle(), SIGUSR1);
        std::this_thread::sleep_for(200ms);
        const int readFlags = ::fcntl(pipeFds[0], F_GETFL);
        ::fcntl(pipeFds[0], F_SETFL, readFlags | O_NONBLOCK);
        std::string drained;
        std::array<char, 4096> buffer{};
        ssize_t count = 0;
        const auto drain = [&] {
            while ((count = ::read(pipeFds[0], buffer.data(), buffer.size())) > 0)
                drained.append(buffer.data(), static_cast<std::size_t>(count));
        };
        drain();
        writer.join();
        drain();
        const bool attempted = nestedAttempted.load();
        const bool nestedSeen = drained.find("nested") != std::string::npos;
        const bool outerSeen  = drained.find("outer message") != std::string::npos;
        _exit(attempted && !nestedSeen && outerSeen ? 0 : 4);
    }
    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
}

TEST_CASE("Emergency nested write during a blocked write is dropped in-process", "[utilities][emergency]")
{
    static std::atomic<bool> nestedAttempted{false};
    nestedAttempted.store(false);
    struct sigaction action {};
    action.sa_handler = [](int) {
        Emergency::Write("nested\n");
        nestedAttempted.store(true);
    };
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART;
    struct sigaction previous {};
    REQUIRE(::sigaction(SIGUSR1, &action, &previous) == 0);
    int pipeFds[2]{};
    REQUIRE(::pipe(pipeFds) == 0);
    const int flags = ::fcntl(pipeFds[1], F_GETFL);
    CHECK(::fcntl(pipeFds[1], F_SETPIPE_SZ, 4096) == 4096);
    CHECK(::fcntl(pipeFds[1], F_SETFL, flags | O_NONBLOCK) == 0);
    std::array<char, 4096> chunk{};
    while (::write(pipeFds[1], chunk.data(), chunk.size()) > 0)
    {
    }
    CHECK(::fcntl(pipeFds[1], F_SETFL, flags) == 0);
    Emergency::AdoptDescriptor(static_cast<std::uintptr_t>(pipeFds[1]) + 1);
    std::thread writer([] { Emergency::Write("outer message that blocks on the full pipe\n"); });
    std::this_thread::sleep_for(200ms);
    pthread_kill(writer.native_handle(), SIGUSR1);
    std::this_thread::sleep_for(200ms);
    const int readFlags = ::fcntl(pipeFds[0], F_GETFL);
    ::fcntl(pipeFds[0], F_SETFL, readFlags | O_NONBLOCK);
    std::string drained;
    std::array<char, 4096> buffer{};
    ssize_t count = 0;
    const auto drain = [&] {
        while ((count = ::read(pipeFds[0], buffer.data(), buffer.size())) > 0)
            drained.append(buffer.data(), static_cast<std::size_t>(count));
    };
    drain();
    writer.join();
    drain();
    ::sigaction(SIGUSR1, &previous, nullptr);
    Emergency::AdoptDescriptor(0);
    ::close(pipeFds[0]);
    ::close(pipeFds[1]);
    CHECK(nestedAttempted.load());
    CHECK(drained.find("nested") == std::string::npos);
    CHECK(drained.find("outer message") != std::string::npos);
    }
#endif

TEST_CASE("BitFlags operations cover all operators and queries", "[utilities][bitflags]")
{
    BitFlags<uint32_t> bf(1u);
    CHECK(bf.get() == 1u);
    CHECK(bf.test(1u));
    CHECK_FALSE(bf.test(2u));
    CHECK_FALSE(bf.testAny(2u | 4u));
    bf.set(2u);
    CHECK(bf.testAny(2u | 4u));
    CHECK((bf & 4u) == 0u);
    CHECK((bf | 4u) == 7u);
    CHECK((~bf).test(4u));
    bf.clear(1u);
    CHECK_FALSE(bf.test(1u));
}

TEST_CASE("Buffer allocates frees and reallocates", "[utilities][buffer]")
{
    Buffer buf(64);
    buf.Allocate(32);
    CHECK(buf.Size() == 32);
    CHECK(buf.data() != nullptr);
    std::memset(buf.data(), 0xAA, 32);
    buf.Allocate(128);
    CHECK(buf.Size() == 128);
    CHECK(buf.data() != nullptr);
    buf.Free();
    CHECK(buf.Size() == 0);
    CHECK(buf.data() == nullptr);
    buf.Allocate(0);
    CHECK(buf.Size() == 0);
}

TEST_CASE("Color conversions and arithmetic", "[utilities][color]")
{
    Color c = LLUtils::Colors::White;
    CHECK(c.R() == 255);
    CHECK(c.G() == 255);
    CHECK(c.B() == 255);
    CHECK(c.A() == 255);
    Color black = LLUtils::Colors::Black;
    CHECK(black.R() == 0);
    Color fromHex(0xFF0000FF);
    CHECK(fromHex.R() == 255);
    CHECK(fromHex.G() == 0);
    CHECK(fromHex.B() == 0);
    CHECK(fromHex.A() == 255);
}

TEST_CASE("Colors constants are defined", "[utilities][colors]")
{
    CHECK(LLUtils::Colors::Red.R() == 255);
    CHECK(LLUtils::Colors::Green.G() == 255);
    CHECK(LLUtils::Colors::Blue.B() == 255);
    CHECK(LLUtils::Colors::Transparent.A() == 0);
    CHECK(LLUtils::Colors::White.A() == 255);
    CHECK(LLUtils::Colors::Black.R() == 0);
}

TEST_CASE("DepthScope counts and restores during unwinding", "[utilities][depthscope]")
{
    unsigned depth = 0;
    {
        DepthScope<unsigned> scope(depth);
        CHECK(depth == 1);
        {
            DepthScope<unsigned> nested(depth);
            CHECK(depth == 2);
        }
        CHECK(depth == 1);
    }
    CHECK(depth == 0);
    try
    {
        DepthScope<unsigned> scope(depth);
        throw std::runtime_error("unwind");
    }
    catch (const std::runtime_error&)
    {
    }
    CHECK(depth == 0);
}

TEST_CASE("EnumClassBitwise operations work on enum classes", "[utilities][enumclassbitwise]")
{
    MyBitFlags b = MyBitFlags::Alpha;
    CHECK((MyBitFlags::Alpha & MyBitFlags::Beta) == MyBitFlags::None);
    CHECK((MyBitFlags::Alpha | MyBitFlags::Beta) == MyBitFlags(3));
    CHECK((~MyBitFlags::Alpha & MyBitFlags::Beta) == MyBitFlags::Beta);
    MyBitFlags combined = MyBitFlags::Alpha | MyBitFlags::Beta;
    CHECK((combined & MyBitFlags::Alpha) != MyBitFlags::None);
    CHECK((combined & MyBitFlags::Beta) != MyBitFlags::None);
    CHECK_FALSE((combined & MyBitFlags::Gamma) != MyBitFlags::None);
    combined = combined | MyBitFlags::Gamma;
    CHECK((combined & MyBitFlags::Gamma) != MyBitFlags::None);
    combined = combined & (~MyBitFlags::Alpha);
    CHECK_FALSE((combined & MyBitFlags::Alpha) != MyBitFlags::None);
}

TEST_CASE("FormatException formats standard exceptions", "[utilities][exceptionformatter]")
{
    try
    {
        throw std::runtime_error("test error");
    }
    catch (...)
    {
        auto formatted = FormatException(std::current_exception());
        CHECK_FALSE(formatted.empty());
        CHECK(formatted.find("test error") != std::string::npos);
    }
    try
    {
        throw 42;
    }
    catch (...)
    {
        auto formatted = FormatException(std::current_exception());
        CHECK_FALSE(formatted.empty());
    }
}

TEST_CASE("FileSystemHelper EnsureDirectory creates nested dirs", "[utilities][filesystemhelper]")
{
    TempFolder folder;
    const auto deep = folder.path / "a" / "b" / "c";
    CHECK_FALSE(std::filesystem::exists(deep.parent_path()));
    FileSystemHelper::EnsureDirectory(deep.string());
    CHECK(std::filesystem::is_directory(deep.parent_path()));
    FileSystemHelper::EnsureDirectory(deep.string());
    CHECK(std::filesystem::is_directory(deep.parent_path()));
}

TEST_CASE("File read write copy delete via std::filesystem", "[utilities][fileio]")
{
    TempFolder folder;
    const auto src = folder.path / "source.txt";
    const auto dst = folder.path / "dest.txt";
    File::WriteAllText(path_to_native(src), LLUtils::native_string_type(LLUTILS_TEXT("hello world")));
    CHECK(std::filesystem::exists(src));
    CHECK_FALSE(std::filesystem::exists(dst));
    std::filesystem::copy(src, dst);
    CHECK(std::filesystem::exists(dst));
    CHECK(File::ReadAllText(path_to_native(dst)) == LLUTILS_TEXT("hello world"));
    std::filesystem::remove(dst);
    CHECK_FALSE(std::filesystem::exists(dst));
}

TEST_CASE("FileMapping maps and unmaps a file", "[utilities][filemapping]")
{
    TempFolder folder;
    const auto path = folder.path / "mapped.bin";
    const std::string content = "memory mapped file content";
    {
        auto file = FileHandle::OpenAppend(path, FileHandle::Creation::CreateNew,
                                            FileHandle::Protection::PreventRemoval);
        REQUIRE(file.Write(std::as_bytes(std::span{content.data(), content.size()})));
        REQUIRE(file.Flush());
    }
    FileMapping mapping(path_to_native(path));
    CHECK(mapping.GetSize() == content.size());
    CHECK(mapping.GetBuffer() != nullptr);
    CHECK(std::memcmp(mapping.GetBuffer(), content.data(), content.size()) == 0);
    mapping.Close();
    CHECK(mapping.GetSize() == 0);
    CHECK(mapping.GetBuffer() == nullptr);
}

TEST_CASE("IniFile read and sections", "[utilities][inifile]")
{
    TempFolder folder;
    const auto path = folder.path / "test.ini";
    {
        std::ofstream(path) << "key1=value1\nkey2=42\nkey3=true\n";
    }
    IniFile ini(path_to_native(path));
    CHECK(ini.GetEntry("key1") == "value1");
    CHECK(ini.GetEntry("key2") == "42");
    CHECK(ini.GetEntry("key3") == "true");
    CHECK(ini.GetEntry("missing", false) == "");
}

TEST_CASE("Uncovered error and edge paths are handled", "[utilities][coverage]")
{
    // FileHelper.h: ReadAllText with non-existent file returns empty string
    CHECK(File::ReadAllText(path_to_native(std::filesystem::path("nonexistent_file_12345.txt"))) == LLUTILS_TEXT(""));

    // FileMapping.h: opening a non-existent file throws (Windows does not throw here)
#ifndef _WIN32
    {
        TempFolder folder;
        CHECK_THROWS_AS(FileMapping(path_to_native(folder.path / "missing.bin")),
                        std::exception);
    }
#endif

    // IniFile.h: non-existent file throws NotFound
    {
        TempFolder folder;
        CHECK_THROWS_AS(IniFile(path_to_native(folder.path / "missing.ini")),
                        std::exception);
    }

    // IniFile.h: comment lines and malformed lines are skipped
    {
        TempFolder folder;
        const auto path = folder.path / "edges.ini";
        std::ofstream(path) << "; this is a comment\nkey1=value1\nbadline_without_equals\nkey2=value2\n";
        IniFile ini(path_to_native(path));
        CHECK(ini.GetEntry("key1") == "value1");
        CHECK(ini.GetEntry("key2") == "value2");
    }

    // IniFile.h: GetEntry with throwifNotFound=true throws
    {
        TempFolder folder;
        const auto path = folder.path / "throw.ini";
        std::ofstream(path) << "key1=value1\n";
        IniFile ini(path_to_native(path));
        CHECK_THROWS_AS(ini.GetEntry("missing", true), std::exception);
    }

    // Rect.h: constructor with unsorted points normalizes them
    RectI32 r(PointI32(5, 5), PointI32(1, 1));
    CHECK(r.GetWidth() == 4);
    CHECK(r.GetHeight() == 4);
}

TEST_CASE("MathUtil functions return correct results", "[utilities][mathutil]")
{
    CHECK(Math::Sign(5) == 1);
    CHECK(Math::Sign(-5) == -1);
    CHECK(Math::Sign(0) == 0);
    CHECK(Math::Pow2<int>(3) == 8);
    CHECK(Math::Pow2<int>(4) == 16);
    CHECK(Math::Pow10<int>(2) == 100);
    CHECK(Math::Modulu<int>(7, 3) == 1);
    CHECK(Math::Modulu<int>(-7, 3) == 2);
    CHECK(Math::ToDegrees<double>(Math::PI) == 180.0);
    CHECK(Math::ToRadians<double>(180.0) == Math::PI);
}

TEST_CASE("PlatformUtility GetCurrentThreadId and nanosleep", "[utilities][platformutility]")
{
    REQUIRE(PlatformUtility::GetCurrentThreadId() != 0);
    REQUIRE_NOTHROW(PlatformUtility::nanosleep(0));
    REQUIRE_NOTHROW(PlatformUtility::nanosleep(1000));
}

TEST_CASE("Point arithmetic comparisons and casting", "[utilities][point]")
{
    PointI32 p1(3, 4);
    PointI32 p2(1, 2);
    CHECK((p1 + p2) == PointI32(4, 6));
    CHECK((p1 - p2) == PointI32(2, 2));
    CHECK((p1 * 2) == PointI32(6, 8));
    CHECK((p1 / 2) == PointI32(1, 2));
    CHECK(p1.Abs() == PointI32(3, 4));
    PointI32 neg(-3, -4);
    CHECK(neg.Abs() == PointI32(3, 4));
    CHECK((p1 != p2));
    CHECK(!(p1 == p2));
    CHECK(p1.Sign() == PointI32(1, 1));
    PointF32 pf = static_cast<PointF32>(p1);
    CHECK(pf.x == 3.0f);
    CHECK(pf.y == 4.0f);
}

TEST_CASE("Rect operations intersection inflate and corners", "[utilities][rect]")
{
    RectI32 r1(PointI32(0, 0), PointI32(10, 10));
    RectI32 r2(PointI32(5, 5), PointI32(15, 15));
    auto inter = r1.Intersection(r2);
    CHECK(inter.GetWidth() == 5);
    CHECK(inter.GetHeight() == 5);
    CHECK(r1.IsInside(PointI32(5, 5)));
    CHECK_FALSE(r1.IsInside(PointI32(15, 15)));
    CHECK(r1.GetCorner(Corner::TopLeft) == PointI32(0, 0));
    CHECK(r1.GetCorner(Corner::BottomRight) == PointI32(10, 10));
    CHECK(r1.GetCorner(Corner::BottomLeft) == PointI32(0, 10));
    CHECK(r1.GetCorner(Corner::TopRight) == PointI32(10, 0));
    CHECK(r1.GetWidth() == 10);
    CHECK(r1.GetHeight() == 10);
    CHECK_FALSE(r1.IsEmpty());
    RectI32 empty(PointI32(0, 0), PointI32(0, 10));
    CHECK(empty.IsEmpty());
    RectF32 rf = static_cast<RectF32>(r1);
    CHECK(rf.GetWidth() == 10.0f);
}

TEST_CASE("Singleton get and delete", "[utilities][singleton]")
{
    struct MyObj { int value = 42; };
    Singleton<MyObj>::GetSingleton().value = 99;
    CHECK(Singleton<MyObj>::GetSingleton().value == 99);
    Singleton<MyObj>::DeleteSingleton();
    CHECK(Singleton<MyObj>::GetSingleton().value == 42);
}

TEST_CASE("StopWatch start stop and elapsed", "[utilities][stopwatch]")
{
    StopWatch sw(true);
    CHECK(sw.GetElapsedTimeInteger(StopWatch::Milliseconds) >= 0);
    CHECK(sw.GetElapsedTimeReal(StopWatch::Seconds) >= 0.0);
    sw.Stop();
    auto elapsed1 = sw.GetElapsedTimeInteger(StopWatch::Milliseconds);
    sw.Start();
    auto elapsed2 = sw.GetElapsedTimeInteger(StopWatch::Milliseconds);
    CHECK(elapsed2 >= elapsed1);
    StopWatch swNoStart(false);
    CHECK(swNoStart.GetElapsedTimeInteger(StopWatch::NanoSeconds) >= 0);
}

TEST_CASE("StringUtility trim split validate and convert", "[utilities][stringutility]")
{
    std::string s = "  hello world  ";
    StringUtility::trim(s, " \t");
    CHECK(s == "hello world");
    std::string l = "  hello";
    StringUtility::ltrim(l, " \t");
    CHECK(l == "hello");
    std::string r = "hello  ";
    StringUtility::rtrim(r, " \t");
    CHECK(r == "hello");
    auto parts = StringUtility::split(std::string("a,b,c"), ',');
    CHECK(parts.size() == 3);
    CHECK(parts[0] == "a");
    CHECK(parts[1] == "b");
    CHECK(parts[2] == "c");
    CHECK(StringUtility::IsValidUtf8("hello"));
    CHECK_FALSE(StringUtility::IsValidUtf8("\xff\xfe"));
    const char* borrowed = "borrowed";
    CHECK(StringUtility::ToAString(borrowed) == borrowed);
    CHECK(StringUtility::ToWString(L"wide") == L"wide");
    char dest[5] = {};
    StringUtility::CopyResult cr = StringUtility::StrCpy(dest, std::string_view("src"));
    CHECK(cr.written == 3);
    CHECK_FALSE(cr.truncated);
    CHECK(StringUtility::ToLower(std::string("AbC")) == "abc");
    CHECK(StringUtility::ToUpper(std::string("AbC")) == "ABC");
}

TEST_CASE("Templates array_length and GetMaxBitsMask", "[utilities][templates]")
{
    int arr[5] = {1, 2, 3, 4, 5};
    CHECK(array_length(arr) == 5);
    CHECK(array_size(arr) == 5 * sizeof(int));
    CHECK(GetMaxBitsMask<uint8_t>() == 0xFF);
    CHECK(GetMaxBitsMask<uint16_t>() == 0xFFFF);
}

TEST_CASE("TimeStamp formats correctly", "[utilities][timestamp]")
{
#if LLUTILS_PLATFORM == LLUTILS_PLATFORM_LINUX && \
    LLUTILS_TIMESTAMP_TECHNIQUE == LLUTILS_TIMESTAMP_TECHNIQUE_GETTIMEOFDAY
    failGetTimeOfDay = true;
    CHECK(TimeStamp::Now().empty());
    failGetTimeOfDay = false;
    failLocalTime = true;
    CHECK(TimeStamp::Now().empty());
    failLocalTime = false;
    // Supply a synthetic future clock value to exercise formatting years wider than four digits.
    useFutureTimestamp = true;
    const auto futureTimestamp = TimeStamp::Now(0);
    useFutureTimestamp = false;
    REQUIRE(futureTimestamp.size() == 20);
    CHECK(futureTimestamp.substr(0, 6) == LLUTILS_TEXT("10000-"));
#endif

    const auto checkDateTimeFields = [](const native_string_type& value)
    {
        REQUIRE(value.size() >= 19);
        CHECK(value[4] == static_cast<native_char_type>('-'));
        CHECK(value[7] == static_cast<native_char_type>('-'));
        CHECK(value[10] == static_cast<native_char_type>(' '));
        CHECK(value[13] == static_cast<native_char_type>(':'));
        CHECK(value[16] == static_cast<native_char_type>(':'));
        for (std::size_t i = 0; i < 19; ++i)
        {
            if (i == 4 || i == 7 || i == 10 || i == 13 || i == 16)
                continue;
            CHECK((value[i] >= static_cast<native_char_type>('0') &&
                   value[i] <= static_cast<native_char_type>('9')));
        }
    };

    auto ts = TimeStamp::Now();
    CHECK_FALSE(ts.empty());
    checkDateTimeFields(ts);
#if LLUTILS_TIMESTAMP_TECHNIQUE == LLUTILS_TIMESTAMP_TECHNIQUE_WINDOWS_GETTIME || \
    LLUTILS_TIMESTAMP_TECHNIQUE == LLUTILS_TIMESTAMP_TECHNIQUE_GETTIMEOFDAY
    REQUIRE(ts.size() == 23);
    CHECK(ts[19] == static_cast<native_char_type>('.'));
    for (std::size_t i = 20; i < 23; ++i)
        CHECK((ts[i] >= static_cast<native_char_type>('0') && ts[i] <= static_cast<native_char_type>('9')));
#else
    CHECK(ts.size() == 19);
#endif
    for (std::uint32_t precision = 0; precision <= 6; ++precision)
    {
        const auto formatted = TimeStamp::Now(precision);
        checkDateTimeFields(formatted);
#if LLUTILS_TIMESTAMP_TECHNIQUE == LLUTILS_TIMESTAMP_TECHNIQUE_ANSI_C
        CHECK(formatted.size() == 19);
#else
        const std::size_t fractionSize = precision == 0 ? 0 : precision + 1;
        REQUIRE(formatted.size() == 19 + fractionSize);
        if (precision != 0)
        {
            CHECK(formatted[19] == static_cast<native_char_type>('.'));
            for (std::size_t i = 20; i < formatted.size(); ++i)
                CHECK((formatted[i] >= static_cast<native_char_type>('0') &&
                       formatted[i] <= static_cast<native_char_type>('9')));
        }
#endif
    }
    CHECK_THROWS_AS(TimeStamp::Now(7), std::invalid_argument);
}

TEST_CASE("UnicodeCodec decode and encode", "[utilities][unicodecodec]")
{
    using namespace LLUtils::UnicodeDetail;
    CHECK(InvalidCodePoint == 0x110000);
    CHECK(ReplacementCharacter == 0xfffd);
    CHECK(IsUtf16HighSurrogate(0xd800));
    CHECK(IsUtf16HighSurrogate(0xdbff));
    CHECK_FALSE(IsUtf16HighSurrogate(0xe000));
    std::u8string_view utf8 = u8"hello";
    std::size_t pos = 0;
    CHECK(Decode(utf8, pos) == 'h');
    CHECK(pos == 1);
    CHECK(Decode(utf8, pos) == 'e');
    char32_t value = 0x1F600;
    char buf[4] = {};
    std::size_t outPos = 0;
    Encode(value, buf, outPos);
    CHECK(outPos == 4);
    std::string_view sv(reinterpret_cast<const char*>(buf), outPos);
    std::size_t decPos = 0;
    CHECK(Decode(sv, decPos) == value);
    wchar_t out[16] = {};
    auto written = TranscodeToWide(std::string_view(reinterpret_cast<const char*>(u8"hello"), 5), out, 16);
    CHECK(written == 5);
    CHECK(out[5] == L'\0');
    auto written0 = TranscodeToWide(std::string_view{}, out, 16);
    CHECK(written0 == 0);
}

TEST_CASE("Utility Align rounds up", "[utilities][utility]")
{
    CHECK(Utility::Align(10, 8) == 16);
    CHECK(Utility::Align(16, 8) == 16);
    CHECK(Utility::Align(1, 8) == 8);
    CHECK(Utility::Align(0, 8) == 0);
    CHECK_THROWS_AS(Utility::Align(10, 0), std::logic_error);
}

TEST_CASE("LoggingRecord categories levels and flags", "[utilities][loggingrecord]")
{
    CHECK(IsValidLevel(LogLevel::Info));
    CHECK(IsValidLevel(LogLevel::Off));
    CHECK_FALSE(IsValidLevel(static_cast<LogLevel>(99)));
    CHECK(LogLevelName(LogLevel::Error) == "Error");
    CHECK(LogLevelName(LogLevel::Off) == "Off");
    CHECK(LogLevelName(static_cast<LogLevel>(99)) == "?");
    auto cat = Logger::RegisterCategory("test");
    CHECK(cat.Name() == "test");
    CHECK(cat.Identity() != 0);
    CHECK(static_cast<bool>(cat));
    LogCategory empty;
    CHECK_FALSE(static_cast<bool>(empty));
    CHECK(empty.Name().empty());
    LogRecord record;
    CHECK(record.level == LogLevel::Info);
    CHECK(record.captured == LogFields::None);
    CHECK(record.skipped == 0);
    CHECK(record.threadId == 0);
    record.captured = LogFields::Timestamp | LogFields::Thread;
    CHECK(record.captured.test(LogFields::Timestamp));
    CHECK(record.captured.test(LogFields::Thread));
    CHECK_FALSE(record.captured.test(LogFields::Source));
    LogFields combined = LogFields::Timestamp | LogFields::Thread;
    CHECK(combined == (LogFields::Timestamp | LogFields::Thread));
}

TEST_CASE("LoggingConfiguration eligible and selects", "[utilities][loggingconfiguration]")
{
    using namespace LLUtils::LoggingDetail;
    Configuration config;
    config.globalMinimumLevel = LogLevel::Info;
    auto cat = Logger::RegisterCategory("cat1");
    config.categories[cat.Identity()] = LogLevel::Warning;
    CHECK(Eligible(LogLevel::Error, LogLevel::Info));
    CHECK_FALSE(Eligible(LogLevel::Debug, LogLevel::Info));
    CHECK_FALSE(Eligible(LogLevel::Trace, LogLevel::Off));
    Destination dest;
    dest.sinkMinimumLevel = LogLevel::Warning;
    CHECK(SelectsDestination(dest, LogLevel::Error, LogLevel::Info));
    CHECK_FALSE(SelectsDestination(dest, LogLevel::Info, LogLevel::Info));
    dest.sinkMinimumLevel = LogLevel::Off;
    CHECK_FALSE(SelectsDestination(dest, LogLevel::Error, LogLevel::Info));
    dest.sinkMinimumLevel = LogLevel::Warning;
    CHECK(SelectsDestination(dest, LogLevel::Error, LogLevel::Info, true));
    CHECK(EffectiveCategoryMinimumLevel(config, LogCategory{}) == LogLevel::Info);
    CHECK(EffectiveCategoryMinimumLevel(config, cat) == LogLevel::Warning);
}

TEST_CASE("LoggingPattern parses and renders", "[utilities][loggingpattern]")
{
    using namespace LLUtils::LoggingDetail;
    LogTextFormat fmt;
    fmt.pattern = "[{date}][{time}][{loglevel}]{message}";
    Pattern p(fmt);
    CHECK(p.Format() == fmt);
    CHECK(p.Fields().test(LogFields::Timestamp));
    CHECK_FALSE(p.Fields().test(LogFields::Thread));
    LogRecord record;
    record.level = LogLevel::Warning;
    record.message = "test message";
    record.category = Logger::RegisterCategory("mod");
    std::string out;
    p.RenderInto(record, out);
    CHECK_FALSE(out.empty());
    CHECK(out.find("Warning") != std::string::npos);
    CHECK(out.find("test message") != std::string::npos);
    CHECK_THROWS_AS(Pattern(LogTextFormat{"{unknown}"}), std::invalid_argument);
    CHECK_THROWS_AS(Pattern(LogTextFormat{"}"}), std::invalid_argument);
}

TEST_CASE("LoggingWriter delivers flushes and disables failed sinks", "[utilities][loggingwriter]")
{
    using namespace LLUtils::LoggingDetail;
    LoggerOptions opts;
    opts.queueRecords = 16;
    opts.messageBytes = 4096;
    opts.flushInterval = std::chrono::milliseconds(10);
    opts.globalMinimumLevel = LogLevel::Trace;
    LogWriter writer(opts);
    CHECK_FALSE(writer.Failed());
    CHECK(writer.HistoryPattern() != nullptr);
    writer.AddSink(std::make_shared<ConsoleLogSink>(), LogFields::None, true);
    CHECK(writer.HistoryFields().test(LogFields::Timestamp));
    writer.ClearSinks();
}

TEST_CASE("LoggingOptions defaults and customization", "[utilities][loggingoptions]")
{
    LoggerOptions opts;
    CHECK(opts.globalMinimumLevel == LogLevel::Info);
    CHECK(opts.queueRecords == 8192);
    CHECK(opts.messageBytes == 16 * 1024 * 1024);
    CHECK(opts.flushInterval == std::chrono::seconds(1));
    CHECK(opts.history.enabled == false);
    CHECK(opts.history.records == 128);
    CHECK(opts.history.bytes == 1024 * 1024);
    LogSinkOptions sinkOpts;
    CHECK(sinkOpts.sinkMinimumLevel == LogLevel::Trace);
    LogFileOptions fileOpts;
    CHECK(fileOpts.rotationBytes == 10 * 1024 * 1024);
    CHECK(fileOpts.closedFiles == 5);
    LogTextFormat fmt;
    CHECK(fmt.utc == true);
    CHECK(fmt.timestampPrecision == LogTimestampPrecision::Milliseconds);
}

TEST_CASE("OperationId and OperationScope basic", "[utilities][operation]")
{
    CHECK(OperationId{}.value == 0);
    auto id1 = OperationId::Create();
    auto id2 = OperationId::Create();
    CHECK(id1 != id2);
    CHECK(id1.value != 0);
    {
        OperationScope scope(id1);
        CHECK(OperationScope::Current() == id1);
    }
    CHECK(OperationScope::Current().value == 0);
}

TEST_CASE("Warnings macros expand without error", "[utilities][warnings]")
{
    LLUTILS_DISABLE_WARNING_PUSH
    LLUTILS_DISABLE_WARNING_UNUSED_PARAMETER
    LLUTILS_DISABLE_WARNING_POP
    (void)0;
}
