/*
Copyright (c) 2021 Lior Lahav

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

#if !defined(__cpp_char8_t) || __cpp_char8_t < 201811L
    #error "LLUtils StringUtility requires C++23 with native char8_t support."
#endif

#include "StringDefs.h"
#include "UnicodeCodec.h"
#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

#if !defined(__cpp_lib_string_resize_and_overwrite) || __cpp_lib_string_resize_and_overwrite < 202110L
    #error "LLUtils StringUtility requires C++23 string resize_and_overwrite support."
#endif

namespace LLUtils
{
    // Narrow strings are UTF-8; wchar_t is UTF-16 at 16 bits and UTF-32 at 32 bits.
    // No operation consults the locale. See docs/StringEncoding.md for the full contract.
    class StringUtility
    {
        static_assert(CHAR_BIT == 8 && (sizeof(wchar_t) == 2 || sizeof(wchar_t) == 4),
                      "StringUtility requires 8-bit bytes and 16- or 32-bit wchar_t.");

        template <class Char>
        static constexpr bool IsCharacter = std::is_same_v<Char, char> || std::is_same_v<Char, char8_t> ||
                                            std::is_same_v<Char, wchar_t>;

        template <class String>
        static constexpr bool IsString = std::is_same_v<String, std::string> || std::is_same_v<String, std::u8string> ||
                                         std::is_same_v<String, std::wstring>;

        template <class Char>
            requires IsCharacter<Char>
        static std::basic_string_view<Char> View(const Char* text)
        {
            if (text == nullptr)
                throw std::invalid_argument("Null string input");
            return text;
        }

        template <class Char>
            requires IsCharacter<Char>
        static std::basic_string_view<Char> View(const std::basic_string<Char>& text)
        {
            return text;
        }

        template <class Char>
            requires IsCharacter<Char>
        static std::basic_string_view<Char> View(std::basic_string_view<Char> text)
        {
            return text;
        }

        // Scalar transcoding lives in UnicodeCodec.h so the logging crash path shares one decoder.
        // These forwarders keep the internal call sites below unchanged.
        static constexpr char32_t InvalidCodePoint = UnicodeDetail::InvalidCodePoint;

        template <class Char>
        static constexpr char32_t Decode(std::basic_string_view<Char> text, std::size_t& position) noexcept
        {
            return UnicodeDetail::Decode(text, position);
        }

        template <class Char>
        static constexpr void Encode(char32_t value, Char* output, std::size_t& position) noexcept
        {
            UnicodeDetail::Encode(value, output, position);
        }

      public:

        // Validate without allocating or transcoding; embedded NUL is valid Unicode input.
        [[nodiscard]] static constexpr bool IsValidUtf8(std::string_view text) noexcept
        {
            for (std::size_t position = 0; position < text.size();)
                if (Decode(text, position) == InvalidCodePoint)
                    return false;
            return true;
        }

        template <typename char_type, typename string_type = std::basic_string<char_type>>
        static string_type& rtrim(string_type& s, const char_type* t)
        {
            s.erase(s.find_last_not_of(t) + 1);
            return s;
        }

        template <typename char_type, typename string_type = std::basic_string<char_type>>
        static string_type& ltrim(string_type& s, const char_type* t)
        {
            s.erase(0, s.find_first_not_of(t));
            return s;
        }

        template <typename char_type, typename string_type = std::basic_string<char_type>>
        static string_type& trim(string_type& s, const char_type* t)
        {
            return ltrim(rtrim(s, t), t);
        }

        template <typename string_type, typename char_type>
        static ListString<string_type> split(const string_type& s, char_type delim)
        {
            static_assert(std::is_same_v<typename string_type::value_type, char_type>, "Char type mismatch");
            ListString<string_type> result;
            std::size_t start = 0;
            while (start < s.size())
            {
                const auto delimiter = s.find(delim, start);
                const auto end       = delimiter == string_type::npos ? s.size() : delimiter;
                if (end != start)
                {
                    auto trimmedEnd = end;
                    while (trimmedEnd > start && s[trimmedEnd - 1] == char_type{})
                        --trimmedEnd;
                    // A token containing only NULs still contributes an empty token to the result.
                    result.emplace_back(s.data() + start, trimmedEnd - start);
                }
                start = delimiter == string_type::npos ? s.size() : delimiter + 1;
            }
            return result;
        }  // LCOV_EXCL_LINE -- gcov never credits the closing brace of a return-terminated function

        // Strings and views preserve embedded NULs, while pointers end at the first NUL.
        // Conversion between byte and wide strings rejects malformed Unicode. Identity and
        // char/char8_t copies preserve code units without validation. Null pointers are rejected.
        // The shared codec does the transcoding, so this wrapper adds only the allocation policy:
        // one pass, at most one allocation, no temporary strings and no preliminary zero-fill.
        template <class DST, class SRC>
            requires(IsString<DST> && requires(const SRC& source) { View(source); })
        static DST ConvertString(SRC&& sourceString)
        {
            if constexpr (std::is_same_v<std::remove_cvref_t<SRC>, DST> && !std::is_lvalue_reference_v<SRC> &&
                          !std::is_const_v<std::remove_reference_t<SRC>>)
                return std::forward<SRC>(sourceString);
            else
            {
                const auto source = View(sourceString);
                using SourceChar  = typename decltype(source)::value_type;
                using DestChar    = typename DST::value_type;
                if constexpr (std::is_same_v<SourceChar, DestChar>)
                    return source.empty() ? DST(0, DestChar{}) : DST(source.data(), source.size());
                else
                {
                    // The count constructor lets MSVC Debug iterator-proxy allocation failures propagate.
                    DST result(0, DestChar{});
                    // With identity conversions handled above, char and char8_t can copy the
                    // same UTF-8 bytes. Converting to or from wchar_t requires transcoding
                    // because it uses UTF-16 on Windows and UTF-32 on Linux.
                    if constexpr (!std::is_same_v<SourceChar, wchar_t> && !std::is_same_v<DestChar, wchar_t>)
                    {
                        result.resize_and_overwrite(source.size(),
                                                    [&](DestChar* output, std::size_t) noexcept
                                                    {
                                                        if (!source.empty())
                                                            std::memcpy(output, source.data(), source.size());
                                                        return source.size();
                                                    });
                    }
                    else
                    {
                        // Reserving spare capacity avoids a sizing pass. resize_and_overwrite
                        // also avoids zero-filling storage that the codec will immediately fill.
                        constexpr std::size_t expansion = std::is_same_v<SourceChar, wchar_t>
                                                              ? (sizeof(wchar_t) == 2 ? 3 : 4)
                                                              : 1;
                        if (source.size() > result.max_size() / expansion)
                            throw std::length_error("Converted string allocation bound is too large");
                        bool valid = true;
                        result.resize_and_overwrite(
                            source.size() * expansion,
                            [&](DestChar* output, std::size_t) noexcept
                            {
                                std::size_t written = 0;
                                for (std::size_t position = 0; position < source.size();)
                                {
                                    // Wide ASCII maps directly to UTF-8. The type condition removes
                                    // this shortcut at compile time when the input is a byte string.
                                    if (std::is_same_v<SourceChar, wchar_t> &&
                                        static_cast<std::make_unsigned_t<SourceChar>>(source[position]) < 0x80)
                                    {
                                        output[written++] = static_cast<DestChar>(source[position]);
                                        ++position;
                                    }
                                    else
                                    {
                                        const char32_t value = Decode(source, position);
                                        if (value == InvalidCodePoint)
                                        {
                                            valid = false;
                                            break;
                                        }
                                        Encode(value, output, written);
                                    }
                                }
                                return written;
                            });
                        // The overwrite callback must not throw, so invalid input is reported here.
                        if (!valid)
                            throw std::invalid_argument("Invalid Unicode input");
                    }
#if defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL != 0
                    // MSVC's noexcept string move allocates iterator bookkeeping in Debug. A rare allocation
                    // failure invokes std::terminate before an outer catch can handle it. Copy instead so failure
                    // remains catchable even when return-value elision is disabled.
                    return std::as_const(result);
#else
                    return result;
#endif
                }
            }
        }

        // Inputs convertible to const char* remain borrowed. Other supported inputs produce
        // an owning UTF-8 string.
        template <class Source>
        static auto ToAString(Source&& str)
        {
            if constexpr (std::is_convertible_v<Source, const char*>)
                return static_cast<const char*>(std::forward<Source>(str));
            else
                return ConvertString<std::string>(std::forward<Source>(str));
        }

        // These wrappers return owning strings. They copy lvalues and const inputs but can
        // reuse storage from compatible non-const owning rvalues. Pointers and views are
        // forwarded directly, avoiding an intermediate input string.
        template <class Source>
        static std::wstring ToWString(Source&& str)
        {
            return ConvertString<std::wstring>(std::forward<Source>(str));
        }

        template <class Source>
        static native_string_type ToNativeString(Source&& str)
        {
            return ConvertString<native_string_type>(std::forward<Source>(str));
        }

        template <class Source>
        static default_string_type ToDefaultString(Source&& str)
        {
            return ConvertString<default_string_type>(std::forward<Source>(str));
        }

        struct CopyResult
        {
            std::size_t written;  // Destination code units, excluding NUL.
            bool truncated;
        };

        // The caller supplies valid Unicode without embedded NULs, and the view length is trusted.
        // Capacity includes the appended terminator. Only the truncation boundary is checked,
        // avoiding decoding, terminator scans, allocation, and padding. Overlapping buffers are supported.
        template <class Char>
            requires IsCharacter<Char>
        [[nodiscard]] static CopyResult StrCpy(Char* destination, std::basic_string_view<Char> source,
                                               std::size_t capacity)
        {
            if (capacity == 0)
                return {0, true};
            if (destination == nullptr)
                throw std::invalid_argument("Null string destination");
            const auto written   = UnicodeDetail::FindTruncationBoundary(source, capacity - 1);
            const bool truncated = written < source.size();
            if (written != 0)
                std::memmove(destination, source.data(), written * sizeof(Char));
            destination[written] = Char{};
            return {written, truncated};
        }

        template <class Char, std::size_t N>
            requires IsCharacter<Char>
        [[nodiscard]] static CopyResult StrCpy(Char (&destination)[N], std::basic_string_view<Char> source)
        {
            return StrCpy(destination, source, N);
        }

        // Casing changes only ASCII letters and preserves all non-ASCII code units, including UTF-8 bytes.
        // The local result allows NRVO. Taking the input by value saved copies of temporaries,
        // but benchmarks showed slower calls with short lvalues on both Windows and Linux.
        template <class string_type>
        static string_type ToLower(const string_type& str)
        {
            string_type result = str;
            std::transform(result.begin(), result.end(), result.begin(),
                           [](auto c) { return c >= 'A' && c <= 'Z' ? static_cast<decltype(c)>(c + ('a' - 'A')) : c; });
            return result;
        }

        template <class string_type>
        static string_type ToUpper(const string_type& str)
        {
            string_type result = str;
            std::transform(result.begin(), result.end(), result.begin(),
                           [](auto c) { return c >= 'a' && c <= 'z' ? static_cast<decltype(c)>(c - ('a' - 'A')) : c; });
            return result;
        }
    };
}  // namespace LLUtils
