#pragma once

#include <QString>
#include <QtGlobal>

#include <cstdint>

namespace ses::inference::abi {

enum class OptionalFeature {
    RequestOptionArrays,
    LogCallback,
};

struct RuntimeInfo {
    bool linked = false;
    bool compatible = false;
    bool optionArrays = false;
    bool logCallback = false;
    std::uint32_t version = 0;
    QString buildVersion;
    QString message;
};

// The pinned audio.cpp release uses packed (major << 16 | minor << 8 | patch)
// versions. Compatibility is major-version based; optional entry points are
// gated by the runtime minor because the ABI only adds symbols within a major.
bool hasCompatibleMajor(std::uint32_t expected, std::uint32_t actual);
bool supportsFeature(std::uint32_t actual, OptionalFeature feature);

// Reports the linked runtime, or explains that this build has no C ABI.
RuntimeInfo inspectRuntime();

} // namespace ses::inference::abi
