/*
Copyright (c) 2020 Lior Lahav

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
*/

#pragma once
#ifndef _LLUTILS_TIME_H_
#define _LLUTILS_TIME_H_

#include "Platform.h"
#include "Warnings.h"
#define LLUTILS_TIMESTAMP_TECHNIQUE_ANSI_C 1
#define LLUTILS_TIMESTAMP_TECHNIQUE_WINDOWS_GETTIME 2
#define LLUTILS_TIMESTAMP_TECHNIQUE_GETTIMEOFDAY 3

#if LLUTILS_PLATFORM == LLUTILS_PLATFORM_WIN32
    #define LLUTILS_TIMESTAMP_TECHNIQUE LLUTILS_TIMESTAMP_TECHNIQUE_WINDOWS_GETTIME
#elif LLUTILS_PLATFORM == LLUTILS_PLATFORM_APPLE || LLUTILS_PLATFORM == LLUTILS_PLATFORM_APPLE_IOS || LLUTILS_PLATFORM == LLUTILS_PLATFORM_LINUX
    #define LLUTILS_TIMESTAMP_TECHNIQUE LLUTILS_TIMESTAMP_TECHNIQUE_GETTIMEOFDAY
    #include <sys/time.h>
#else
    #define LLUTILS_TIMESTAMP_TECHNIQUE LLUTILS_TIMESTAMP_TECHNIQUE_ANSI_C
    LLUTILS_WARNING("LLUtils warning: ANSI C timestamp fallback has only second precision.")
#endif



#include <ctime>
#include <cstdint>

#if LLUTILS_TIMESTAMP_TECHNIQUE == LLUTILS_TIMESTAMP_TECHNIQUE_WINDOWS_GETTIME
    #include <Windows.h>
#endif

#include <string>
#include <stdexcept>

#include "StringDefs.h"

namespace LLUtils
{
    
    class TimeStamp
    {

    private:
        struct TimeData
        {
            std::uint32_t year;
            std::uint32_t microseconds;
            std::uint8_t month;
            std::uint8_t day;
            std::uint8_t hour;
            std::uint8_t minute;
            std::uint8_t second;
        };

        static TimeData MakeTimeData(const tm& localTime, std::uint32_t microseconds) noexcept
        {
            return {static_cast<std::uint32_t>(localTime.tm_year + 1900),
                    microseconds,
                    static_cast<std::uint8_t>(localTime.tm_mon + 1),
                    static_cast<std::uint8_t>(localTime.tm_mday),
                    static_cast<std::uint8_t>(localTime.tm_hour),
                    static_cast<std::uint8_t>(localTime.tm_min),
                    static_cast<std::uint8_t>(localTime.tm_sec)};
        }

        static void WriteDigits(native_char_type* output, std::size_t& position, std::uint32_t value,
                                std::size_t width) noexcept
        {
            for (std::size_t i = width; i > 0; --i)
            {
                output[position + i - 1] = static_cast<native_char_type>('0' + value % 10);
                value /= 10;
            }
            position += width;
        }

        static native_string_type FormatTimestamp(const TimeData& time, std::uint32_t precision)
        {
            std::size_t yearWidth = 4;
            for (std::uint32_t year = time.year; year >= 10'000; year /= 10)
                ++yearWidth;

            const std::size_t size = yearWidth + 15 + (precision == 0 ? 0 : precision + 1);
            native_string_type result;
            result.resize_and_overwrite(size, [&](native_char_type* output, std::size_t) noexcept
            {
                std::size_t position = 0;
                WriteDigits(output, position, time.year, yearWidth);
                output[position++] = static_cast<native_char_type>('-');
                WriteDigits(output, position, time.month, 2);
                output[position++] = static_cast<native_char_type>('-');
                WriteDigits(output, position, time.day, 2);
                output[position++] = static_cast<native_char_type>(' ');
                WriteDigits(output, position, time.hour, 2);
                output[position++] = static_cast<native_char_type>(':');
                WriteDigits(output, position, time.minute, 2);
                output[position++] = static_cast<native_char_type>(':');
                WriteDigits(output, position, time.second, 2);
                if (precision != 0)
                {
                    constexpr std::uint32_t divisors[] = {100'000, 10'000, 1'000, 100, 10, 1};
                    output[position++] = static_cast<native_char_type>('.');
                    for (std::uint32_t i = 0; i < precision; ++i)
                        output[position++] = static_cast<native_char_type>(
                            '0' + (time.microseconds / divisors[i]) % 10);
                }
                return position;
            });
            return result;
        }  // LCOV_EXCL_LINE -- gcov cannot attribute the compiler-generated return epilogue

#if LLUTILS_TIMESTAMP_TECHNIQUE == LLUTILS_TIMESTAMP_TECHNIQUE_WINDOWS_GETTIME
        static native_string_type GetTimeStampWindows(std::uint32_t precision)
        {
            SYSTEMTIME localTime;
            std::uint32_t microseconds = 0;
            if (precision <= 3)
            {
                GetLocalTime(&localTime);
                microseconds = static_cast<std::uint32_t>(localTime.wMilliseconds) * 1000;
            }
            else
            {
                FILETIME utcFileTime;
                SYSTEMTIME utcTime;
                // Resolve the Windows 8+ precise API dynamically to retain a legacy fallback.
                using GetPreciseTimeFunction = VOID(WINAPI*)(LPFILETIME);
                static const auto getPreciseTime = []
                {
                    const auto kernel32 = GetModuleHandleW(L"kernel32.dll");
                    return kernel32 ? reinterpret_cast<GetPreciseTimeFunction>(
                                          GetProcAddress(kernel32, "GetSystemTimePreciseAsFileTime"))
                                    : nullptr;
                }();
                if (getPreciseTime)
                    getPreciseTime(&utcFileTime);
                else
                    GetSystemTimeAsFileTime(&utcFileTime);
                if (!FileTimeToSystemTime(&utcFileTime, &utcTime) ||
                    !SystemTimeToTzSpecificLocalTime(nullptr, &utcTime, &localTime))
                    return {};

                ULARGE_INTEGER ticks;
                ticks.LowPart = utcFileTime.dwLowDateTime;
                ticks.HighPart = utcFileTime.dwHighDateTime;
                microseconds = static_cast<std::uint32_t>((ticks.QuadPart % 10'000'000) / 10);
            }

            return FormatTimestamp(TimeData{localTime.wYear,
                                            microseconds,
                                            static_cast<std::uint8_t>(localTime.wMonth),
                                            static_cast<std::uint8_t>(localTime.wDay),
                                            static_cast<std::uint8_t>(localTime.wHour),
                                            static_cast<std::uint8_t>(localTime.wMinute),
                                            static_cast<std::uint8_t>(localTime.wSecond)},
                                   precision);
        }
#endif

#if LLUTILS_TIMESTAMP_TECHNIQUE == LLUTILS_TIMESTAMP_TECHNIQUE_GETTIMEOFDAY
        static native_string_type GetTimeStampTimeOfDay(std::uint32_t precision)
        {
            struct timeval tv{};
            if (gettimeofday(&tv, nullptr) != 0)
                return {};

            const time_t timer = tv.tv_sec;
            tm tm_info{};
            if (localtime_r(&timer, &tm_info) == nullptr)
                return {};

            const auto microseconds = static_cast<std::uint32_t>(tv.tv_usec);
            return FormatTimestamp(MakeTimeData(tm_info, microseconds), precision);
        }
#endif

#if LLUTILS_TIMESTAMP_TECHNIQUE == LLUTILS_TIMESTAMP_TECHNIQUE_ANSI_C
        static native_string_type GetTimeStampAnsiC()
        {
            time_t timer;
            tm tm_info{};
            timer = time(nullptr);
            if (localtime_s(&tm_info, &timer) != 0)
                return {};

            return FormatTimestamp(MakeTimeData(tm_info, 0), 0);
        }
#endif

    public:
        // Precision is the number of fractional digits; 0 to 6 are supported.
        static native_string_type Now(std::uint32_t precision = 3)
        {
            if (precision > 6)
                throw std::invalid_argument("Timestamp precision must be between 0 and 6");
#if LLUTILS_TIMESTAMP_TECHNIQUE == LLUTILS_TIMESTAMP_TECHNIQUE_WINDOWS_GETTIME
                return GetTimeStampWindows(precision);
#elif LLUTILS_TIMESTAMP_TECHNIQUE == LLUTILS_TIMESTAMP_TECHNIQUE_GETTIMEOFDAY
                return GetTimeStampTimeOfDay(precision);
#elif LLUTILS_TIMESTAMP_TECHNIQUE == LLUTILS_TIMESTAMP_TECHNIQUE_ANSI_C
                return GetTimeStampAnsiC();
#else
    #error Unknown timestamp technique
#endif

            
        }

    };
}
#endif //#define _LLUTILS_TIME_H_
