#pragma once

// Move-only RAII wrappers for the audio.cpp C ABI handles, plus the status ->
// Error mapping of DESIGN §7.2. src/inference is the only module that includes
// audiocpp.h; everything else consumes these value types.
//
// Contract reminders the wrappers encode (from include/audiocpp.h):
//   - Freeing NULL is a no-op, so cleanup paths need no null checks.
//   - Handles keep their parents alive internally, so freeing out of order is
//     safe (a session holds its model, a model holds its registry).
//   - Every borrowed output stays valid only until the handle that produced it
//     is freed or mutated; callers must copy before freeing (see Vad.h for the
//     exercised pattern).
//   - audiocpp_last_error() is per-thread: read it immediately after a non-OK
//     status, on the worker thread.

#include "inference/Error.h"

#include <QString>

#include <memory>
#include <string_view>

#if defined(SES_HAS_AUDIOCPP)
#include <audiocpp.h>

namespace ses::inference::abi {

// Copies the per-thread last-error text immediately after a non-OK status.
// Never NULL per the ABI contract.
inline QString copyLastError()
{
    const char* text = audiocpp_last_error();
    return text ? QString::fromUtf8(text) : QString();
}

// Maps an ABI status to the inference error taxonomy, copying the per-thread
// last-error text on the calling (worker) thread. AUDIOCPP_ERR_OUT_OF_RANGE is
// a caller mistake rather than a runtime fault, so it maps to InvalidArgument
// like the other argument-shaped statuses; the DESIGN §7.2 default otherwise
// routes unknown statuses to InferenceRuntime.
inline Error mapStatus(audiocpp_status status)
{
    switch (status) {
    case AUDIOCPP_OK:
        return Error::success();
    case AUDIOCPP_ERR_INVALID_ARGUMENT:
    case AUDIOCPP_ERR_OUT_OF_RANGE:
        return Error::make(ErrCode::InvalidArgument, copyLastError());
    case AUDIOCPP_ERR_UNSUPPORTED_FAMILY:
        return Error::make(ErrCode::UnsupportedFamily, copyLastError());
    case AUDIOCPP_ERR_LOAD_FAILED:
        return Error::make(ErrCode::ModelLoadFailed, copyLastError());
    case AUDIOCPP_ERR_OUT_OF_MEMORY:
        return Error::make(ErrCode::OutOfMemory, copyLastError());
    case AUDIOCPP_ERR_NOT_AVAILABLE:
        return Error::make(ErrCode::NotAvailable, copyLastError());
    case AUDIOCPP_ERR_RUNTIME:
    default:
        return Error::make(ErrCode::InferenceRuntime, copyLastError());
    }
}

namespace detail {

struct RegistryDeleter {
    void operator()(audiocpp_registry* p) const { audiocpp_registry_free(p); }
};
struct ModelDeleter {
    void operator()(audiocpp_model* p) const { audiocpp_model_free(p); }
};
struct SessionDeleter {
    void operator()(audiocpp_session* p) const { audiocpp_session_free(p); }
};
struct OptionsDeleter {
    void operator()(audiocpp_options* p) const { audiocpp_options_free(p); }
};
struct RequestDeleter {
    void operator()(audiocpp_request* p) const { audiocpp_request_free(p); }
};
struct ResultDeleter {
    void operator()(audiocpp_result* p) const { audiocpp_result_free(p); }
};
struct EventDeleter {
    void operator()(audiocpp_event* p) const { audiocpp_event_free(p); }
};

} // namespace detail

// One move-only owner per ABI handle. All are default-constructible (null) so
// error paths and deferred construction stay explicit.
using RegistryHandle = std::unique_ptr<audiocpp_registry, detail::RegistryDeleter>;
using ModelHandle = std::unique_ptr<audiocpp_model, detail::ModelDeleter>;
using SessionHandle = std::unique_ptr<audiocpp_session, detail::SessionDeleter>;
using OptionsHandle = std::unique_ptr<audiocpp_options, detail::OptionsDeleter>;
using RequestHandle = std::unique_ptr<audiocpp_request, detail::RequestDeleter>;
using ResultHandle = std::unique_ptr<audiocpp_result, detail::ResultDeleter>;
using EventHandle = std::unique_ptr<audiocpp_event, detail::EventDeleter>;

// True when `task` is a canonical task token this build knows. Every task-aware
// entry point takes one of these tokens, and a task or mode this build does not
// recognise reads as "unsupported" rather than an error, so tokens are
// validated against the ABI vocabulary before any capability check.
inline bool isKnownTaskToken(const char* task)
{
    if (!task)
        return false;
    const size_t count = audiocpp_task_count();
    for (size_t i = 0; i < count; ++i) {
        const char* token = audiocpp_task_name(i);
        if (token && std::string_view(token) == task)
            return true;
    }
    return false;
}

// Convenience constructor for the CPU backend configuration. threads is the
// caller's clamped value (DESIGN §7.3: physical cores minus two, 1..8).
inline audiocpp_backend_config cpuBackend(int threads)
{
    audiocpp_backend_config config{};
    config.backend = "cpu";
    config.device = 0;
    config.threads = threads;
    return config;
}

#endif // SES_HAS_AUDIOCPP

} // namespace ses::inference::abi
