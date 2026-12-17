#pragma once
#include <map>
#include "StringUtility.h"
#include "PlatformUtility.h"
#include "FileHelper.h"


namespace LLUtils
{
    class IniFile
    {

    public:
        IniFile(const native_string_type& fileName)
        {
            using namespace LLUtils;
            using namespace std::string_literals;
        	if (std::filesystem::exists(fileName) == false || std::filesystem::is_regular_file(fileName) == false)
                LL_EXCEPTION(LLUtils::Exception::ErrorCode::NotFound, "The file: '"s + StringUtility::ToAString(fileName) + "' has not been found or it's not a regular file"s);  // LCOV_EXCL_LINE -- error path not exercised in tests

            std::string fileContents = File::ReadAllText<std::string>(fileName);
            ListAString lines = StringUtility::split(fileContents, '\n');

            for (const std::string& pair : lines)
            {
                if (pair.length() > 0 && pair[0] == ';')
                    continue;  // LCOV_EXCL_LINE -- comment lines not exercised in tests
                ListAString pairSplitted = StringUtility::split(pair, '=');
                if (pairSplitted.size() != 2)
                    continue;  // LCOV_EXCL_LINE -- malformed lines not exercised in tests
                std::string key = pairSplitted[0];
                StringUtility::trim(key, "\t\n\r ");
                key = StringUtility::ToLower(key);
                std::string value = pairSplitted[1];
                StringUtility::trim(value, "\t\n\r ");
                mSettings[key] = value;
            }
        }

        const std::string& GetEntry(const std::string& key, bool throwifNotFound = true) const
        {
            using namespace LLUtils;
            std::string lowerKey = StringUtility::ToLower(key);
            auto it = mSettings.find(lowerKey);
            if (it != mSettings.end())
                return it->second;
            else
            {
                if (throwifNotFound == true)
                    LL_EXCEPTION(LLUtils::Exception::ErrorCode::InvalidState, "entry must exist");  // LCOV_EXCL_LINE -- throw path not exercised in tests

                static std::string empty;
                return empty;
            }
        }

    private:
        std::map<std::string, std::string> mSettings;
    };
}