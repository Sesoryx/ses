#include "inference/abi/Runtime.h"

#if defined(SES_HAS_AUDIOCPP)
#include <audiocpp.h>
#endif

namespace ses::inference::abi {

namespace {

constexpr std::uint32_t kVersionMajorMask = 0xffff0000u;
constexpr std::uint32_t kPinnedAbiMajor = 0;
constexpr unsigned kMinorShift = 8;
constexpr std::uint32_t kMinorMask = 0xffu;

std::uint32_t minorVersion(std::uint32_t version)
{
    return (version >> kMinorShift) & kMinorMask;
}

} // namespace

bool hasCompatibleMajor(std::uint32_t expected, std::uint32_t actual)
{
    return (expected & kVersionMajorMask) == (actual & kVersionMajorMask);
}

bool supportsFeature(std::uint32_t actual, OptionalFeature feature)
{
    if (!hasCompatibleMajor(kPinnedAbiMajor << 16, actual))
        return false;

    switch (feature) {
    case OptionalFeature::RequestOptionArrays:
        return minorVersion(actual) >= 2;
    case OptionalFeature::LogCallback:
        return minorVersion(actual) >= 3;
    }
    return false;
}

RuntimeInfo inspectRuntime()
{
    RuntimeInfo info;
#if defined(SES_HAS_AUDIOCPP)
    static_assert(AUDIOCPP_ABI_VERSION_MAJOR == kPinnedAbiMajor,
                  "Update the runtime ABI gate when changing the audio.cpp pin");
    info.linked = true;
    info.version = audiocpp_abi_version();
    info.compatible = hasCompatibleMajor(kPinnedAbiMajor << 16,
                                         info.version);
    info.optionArrays = info.compatible
        && supportsFeature(info.version, OptionalFeature::RequestOptionArrays);
    info.logCallback = info.compatible
        && supportsFeature(info.version, OptionalFeature::LogCallback);

    if (!info.compatible) {
        info.message = QStringLiteral("The audio.cpp runtime has an incompatible C ABI.");
        return info;
    }

    const char* version = audiocpp_build_version();
    if (version)
        info.buildVersion = QString::fromUtf8(version);
    info.message = QStringLiteral("audio.cpp %1 is linked (ABI %2.%3.%4).")
        .arg(info.buildVersion.isEmpty() ? QStringLiteral("unknown") : info.buildVersion)
        .arg((info.version >> 16) & 0xffu)
        .arg((info.version >> 8) & 0xffu)
        .arg(info.version & 0xffu);
#else
    info.message = QStringLiteral(
        "The audio.cpp C ABI is not configured in this build.");
#endif
    return info;
}

} // namespace ses::inference::abi
