// Compile-gate test: forces every public header under Include/LLUtils to be
// compiled by the test suite so glibc-only calls (e.g. stat64/fstat64 on musl)
// are caught by CI instead of hiding behind a hollow 100% coverage claim.
#include <LLUtils/BitFlags.h>
#include <LLUtils/BoundedWorkQueue.h>
#include <LLUtils/Buffer.h>
#include <LLUtils/Color.h>
#include <LLUtils/Colors.h>
#include <LLUtils/DepthScope.h>
#include <LLUtils/Emergency.h>
#include <LLUtils/EnumClassBitwise.h>
#include <LLUtils/Event.h>
#include <LLUtils/Exception.h>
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
#include <LLUtils/RepetitionLimiter.h>
#include <LLUtils/ScopedFileLock.h>
#include <LLUtils/Singleton.h>
#include <LLUtils/StopWatch.h>
#include <LLUtils/StringDefs.h>
#include <LLUtils/StringUtility.h>
#include <LLUtils/Templates.h>
#include <LLUtils/Thread.h>
#include <LLUtils/TimeStamp.h>
#include <LLUtils/UnicodeCodec.h>
#include <LLUtils/UniqueIDProvider.h>
#include <LLUtils/Utility.h>
#include <LLUtils/Warnings.h>

#include <LLUtils/Logging/LogConfiguration.h>
#include <LLUtils/Logging/LogConsoleSink.h>
#include <LLUtils/Logging/LogEmergencyFile.h>
#include <LLUtils/Logging/LogFileSink.h>
#include <LLUtils/Logging/Logger.h>
#include <LLUtils/Logging/LogOptions.h>
#include <LLUtils/Logging/LogPattern.h>
#include <LLUtils/Logging/LogRecord.h>
#include <LLUtils/Logging/LogWriter.h>
#include <LLUtils/Logging/OperationContext.h>

int main()
{
    return 0;
}
