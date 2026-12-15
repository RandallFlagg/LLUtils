# LLUtils TODO

## General

- Fix all warrnings in the code

## Bugs

### Issue 1 — `dynamic_cast` to `std::nested_exception` in the library (clang-cl only)

#### Where

`Include/LLUtils/ExceptionFormatter.h`, function `Chain()` (lines 172–215). Two casts:

- **Line 190**, inside `catch (const Exception& error)` (LLUtils's own exception type):
  ```cpp
  cause = error.GetDetails().cause;
  if (!cause)
      if (const auto* nested = dynamic_cast<const std::nested_exception*>(&error))
          cause = nested->nested_ptr();
  ```
- **Line 203**, inside `catch (const std::exception& error)` (any standard exception):
  ```cpp
  if (const auto* nested = dynamic_cast<const std::nested_exception*>(&error))
      cause = nested->nested_ptr();
  ```
- Line 198's `dynamic_cast<const std::system_error*>` is **unrelated and known-good** on clang-cl. Do not touch it.

#### What the code is trying to do

`Chain()` walks a cause chain for exception reporting: it `std::rethrow_exception`s the current `std::exception_ptr`, catches it, formats it, extracts the *cause*, and loops. The cause can come from two sources:

1. LLUtils's own stored `Details::cause` (line 188, `Exception` branch only).
2. The standard `std::throw_with_nested()` mechanism: `throw_with_nested(T)` throws an implementation-defined wrapper type that inherits from **both** `T` and `std::nested_exception`. The only way to recover the inner exception from such a wrapper is to cast the caught object (which is `T`, statically) to `std::nested_exception*` and call `nested_ptr()`. That's what lines 190 and 203 do.

- Line 190 covers `throw_with_nested(LLUtils::Exception{...})`: the wrapper still derives from `LLUtils::Exception`, so it lands in the first catch; `Details().cause` is empty, so the fallback cast is the only way to reach the inner exception.
- Line 203 covers `throw_with_nested(std::runtime_error{...})` etc.

#### The bug

On **clang-cl** — i.e. `defined(__clang__) && defined(_MSC_VER)`, Clang targeting the MSVC ABI/STL — `dynamic_cast` to `std::nested_exception*` behaves incorrectly: it can return a **bogus non-null pointer** for objects that are not nested-exception wrappers, and/or crash when `nested_ptr()` is called on the result. Consequences in `Chain()`:

- Bogus cast result → `nested_ptr()` on a wrong object → garbage `exception_ptr` is rethrown next iteration → wrong/duplicated chain output, infinite-looking loops, or a **crash inside the exception-formatting/reporting path** (the worst possible place to crash).
- Silently wrong `nullptr` for a real wrapper → cause chain is silently truncated.

This was observed empirically in CI (`windows-clang-unicode` job); it is a clang-cl/MSVC-STL interaction specific to `std::nested_exception`, since the `std::system_error` cast on line 198 works fine there.

#### Current state (workaround already in tree, library unchanged)

The **tests** are guarded, the library is **not**:

```cpp
// Tests/Logging/TestLoggingException.cpp:322
// clang-cl mishandles dynamic_cast to std::nested_exception (bogus result or crash in the formatter).
#if !(defined(__clang__) && defined(_MSC_VER))
```

Three test blocks are compiled out on clang-cl (lines 323, 356, 392): a 2-level `throw_with_nested` chain, `throw_with_nested(42)` (must render "Unknown/non-standard exception"), a 20-deep chain (must hit `[cause depth limit reached]`), and `throw_with_nested(LLUtils::Exception)` (must show outer + "Caused by:" + inner). This means on clang-cl the library path is currently **untested and broken**, and the bug will reproduce for any clang-cl user who formats a `throw_with_nested` chain.

#### What a fix must accomplish

- Make `Chain()` produce a correct cause chain (or degrade gracefully without crashing) on clang-cl, **without** breaking the working MSVC, GCC, and Clang-on-Linux (glibc and musl) behavior.
- Do not simply delete lines 190/203 — that silently loses the cause for every `throw_with_nested` exception on all platforms.
- Options to evaluate: a minimal upstream-style repro (is this a known clang-cl/MSVC STL `dynamic_cast` bug?), an alternative nested-detection mechanism that doesn't rely on this specific `dynamic_cast`, or a narrowly-scoped clang-cl guard in the library that skips the cast (accepting truncated chains on clang-cl only) — in which case the test guards should be adjusted to assert that degraded behavior instead of being silently compiled out.
- Verification scenarios: `throw_with_nested(runtime_error)` 2-level chain; `throw_with_nested(42)`; `throw_with_nested(LLUtils::Exception)`; 20-deep nested chain hitting the depth limit.

### Issue 2 — Allocation-failure loops in tests (Linux only, test-only, no library impact)

#### Infrastructure

`Tests/Support/AllocFailure.{h,cpp}`. On Linux the test binary links a **replacement global `operator new`/`new[]`** (throwing, nothrow, and aligned variants) backed by `malloc`/`posix_memalign`, driven by a single global `std::atomic<long> remaining` countdown:

- `ArmAllocationFailure(n)` / `AllocationFailureScope(n)`: the next `n` allocations succeed, the **(n+1)-th allocation returns null/throws `std::bad_alloc`**, then it auto-disarms (`remaining = -1`). RAII scope disarms on destruction.
- On non-Linux platforms these are no-op stubs, and every test below is wrapped in `#if LLUTILS_PLATFORM == LLUTILS_PLATFORM_LINUX`.

#### Why loops instead of failing "the" allocation directly

Neither the tests nor the library know how many allocations an operation performs internally before reaching the target allocation site — that count varies with compiler, STL version, allocator, and Debug/Release. So each test is a **self-calibrating brute-force sweep**: for `attempt = 0, 1, 2, …` up to a bound, arm the failure, run the operation, and check for a specific *observable degraded outcome* that only happens if the failure landed exactly on the target site (the library's catch block) and was handled correctly. Attempts where `bad_alloc` escapes into the test's own `catch` are ignored; a final `CHECK(flag)` asserts the degraded outcome was seen at least once. These tests exist to execute the library's OOM catch-blocks so the Alpine CI coverage job can hold its **100% library-line gate** — if a loop bound is too small on some toolchain, the `CHECK` fails loudly rather than silently losing coverage.

#### The five loops

1. **`Tests/Logging/TestLoggingCore.cpp:587`** — "Logger flush survives control allocation failure", ≤100 attempts, single-threaded/synchronous.
   Arms failure around `Logger::Flush()` only. Target: an allocation inside the logger control/flush path. Success criterion: `Flush()` returns `LogResult::OutputFailure` (caught internally) instead of propagating `bad_alloc`. Small bound because flush performs few allocations.

2. **`Tests/Logging/TestLoggingCore.cpp:618–632`** — "Logger writer survives history retention allocation failure", 5 rounds × 120 attempts. **This is the probabilistic/flaky one.**
   History retention (128 records, 1 MB, Trace level) happens on the asynchronous **writer thread** (`LogWriter::Retain`), while the countdown is a single global atomic shared by all threads. The scope only wraps the producer thread's `Log()`+`Flush()` calls, so:
   - the injected failure can be consumed by an allocation on the *wrong* thread/site,
   - the writer thread may allocate after the scope has already disarmed,
   - whether attempt *n* hits the writer's retention allocation is a scheduling race, not deterministic.

   Mitigations already in the test: 4 warm-up `Log`+`Flush` cycles so writer-thread lazy allocations can't consume the failure, and detection requires the failure to be *persistent* (`flushed == OutputFailure && Logger::Flush() == OutputFailure` on a second, unarmed flush). The 5×120 repetition exists purely to give the race enough chances to land. Fix direction: make the aim deterministic (e.g. thread-local countdown in `AllocFailure`, or synchronizing with the writer thread) rather than raising the round count.

3. **`Tests/Logging/TestLoggingException.cpp:423`** — "Exception construction survives system message and stack allocation failures", ≤600 attempts, single-threaded.
   Two targets in one sweep around `Exception::FromSystemError(ENOENT, …)`: if the failure lands when allocating the system error message string, `GetDetails().systemErrorMessage` ends up empty (`messageFailed`); if it lands during stack-trace capture allocation, `stackTrace` ends up empty (`stackFailed`). Loop runs until **both** have been observed. Detected by inspecting the constructed exception's details, not by an escaped exception.

4. **`Tests/Logging/TestLoggingException.cpp:448`** — "Exception dispatch survives listener snapshot allocation failure", ≤600 attempts, single-threaded.
   A subscribed listener increments `observed`. The scope wraps a `LL_EXCEPTION_DONT_THROW(...)` construction, which internally snapshots the listener list (a vector copy) before dispatch. Success criterion: the exception is constructed (`constructed == true`, no `bad_alloc` escaped) but `observed == 0` — i.e. the snapshot allocation failed, the library swallowed it, and dispatch degraded to "no listeners called" instead of crashing/terminating.

5. **`Tests/Utilities/TestPlatformUtility.cpp:379`** — "PlatformUtility GetCallStack survives enrichment allocation failures", ≤600 attempts, single-threaded, Linux-only.
   Uses a `--wrap=dladdr` shim returning a synthetic module `libexample-long-module-name.so` (deliberately longer than SSO so the assignment allocates) and symbol `_Z3foov`. The scope wraps `GetCallStack(0)`. Target: the `moduleName` assignment inside the per-frame enrichment `try/catch` in `PlatformUtility.h` (~lines 272–283). Success criterion: some returned entry's `moduleName != "libexample-long-module-name.so"` (frame kept, enrichment degraded) — detected via `std::any_of` over the stack. (The comment at lines 375–376 explains why a throwing shim can't be used to reach this catch on glibc, where `dladdr` is declared `noexcept`.)

#### Risks / constraints for whoever touches these

- The replacement `operator new` affects the **entire test binary** (Catch2, STL, all threads) — any allocation anywhere consumes the countdown. That's the root cause of loop 2's raciness.
- Bounds (100/120/600) are empirical for current gcc/clang + libstdc++ on glibc and musl. A toolchain change that shifts internal allocation counts or order can make a loop miss its target (`CHECK` failure) or, if someone "fixes" that by deleting the test, silently break the 100% coverage gate.
- Do not resolve by removing the loops or lowering bounds without proving the target catch-blocks are still executed and covered. Preferred fixes reduce nondeterminism (thread-local arming, writer-thread synchronization, size/site-targeted failure) while keeping the observable-degradation assertions.
