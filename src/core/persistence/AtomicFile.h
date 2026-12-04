#pragma once
// Atomic file primitives (DESIGN.md §11, §11.5): temporary file in the same
// directory, flush, fsync, atomic rename, then fsync the directory so the
// rename itself is durable. Every persistent write in ses goes through here.

#include <QByteArray>
#include <QString>

namespace ses::core {

// Writes `bytes` to `path` atomically. On failure the destination is left
// untouched and the temporary file is removed. `error` receives a
// human-readable reason (including "No space left on device").
bool writeFileAtomic(const QString& path, const QByteArray& bytes, QString* error = nullptr);

// Reads a whole file. Returns false with a reason on failure.
bool readFileBytes(const QString& path, QByteArray* out, QString* error = nullptr);

// fsync a directory entry so a preceding rename is durable. Best-effort on
// platforms without directory descriptors.
bool syncDirectory(const QString& dir, QString* error = nullptr);

// Removes a stale temporary file left by an interrupted atomic write.
void removeTemporary(const QString& path);

} // namespace ses::core
