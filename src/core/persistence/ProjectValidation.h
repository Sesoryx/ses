#pragma once
// Project JSON validation + forward-only migrations (DESIGN.md §11.2).
// Shared by ProjectStore (project.json / autosave) and SnapshotJournal
// (content-addressed history objects). Unknown keys are preserved on
// round-trip; newer schemas are refused, never downgraded.

#include "core/model/Project.h"

#include <QByteArray>
#include <QJsonObject>
#include <QString>

namespace ses::core {

enum class ValidationError {
    None,
    InvalidJson,
    MissingField,
    SchemaTooNew,
    Semantic,
};

struct ValidationResult {
    bool ok = false;
    ValidationError reason = ValidationError::None;
    QString error;
};

// Parses + semantically validates canonical project JSON. On success `out`
// (when non-null) receives the migrated Project.
ValidationResult validateProjectJson(const QByteArray& bytes, Project* out = nullptr);
ValidationResult validateProjectJson(const QJsonObject& root, Project* out = nullptr);

// Forward-only migration runner: refuses a newer schema, applies each step
// in order, never drops unknown keys. Returns false with a reason on failure.
bool migrateProjectJson(QJsonObject* root, int currentVersion, QString* error);

} // namespace ses::core
