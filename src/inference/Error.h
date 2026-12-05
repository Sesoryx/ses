#pragma once

#include <QString>

#include <cstdint>

namespace ses::inference {

// The inference error taxonomy of DESIGN §9.1. This is the value type every
// module outside src/inference sees; nothing here may depend on audiocpp.h.
enum class ErrCode : std::uint8_t {
    None = 0,
    InvalidArgument,
    UnsupportedFamily,
    ModelLoadFailed,
    OutOfMemory,
    InferenceRuntime,
    NotAvailable,
    BackendUnavailable,
    Cancelled,
    ModelMissing,
    HashMismatch,
    AbiMismatch,
};

struct Error {
    ErrCode code = ErrCode::None;
    QString message;

    bool ok() const { return code == ErrCode::None; }

    static Error success() { return {}; }
    static Error make(ErrCode code, const QString& message)
    {
        return Error{code, message};
    }
};

} // namespace ses::inference
