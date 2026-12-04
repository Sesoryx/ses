#include "core/persistence/ProjectValidation.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QSet>

#include <algorithm>
#include <limits>

namespace ses::core {

namespace {

ValidationResult fail(ValidationError reason, const QString& text)
{
    ValidationResult r;
    r.ok = false;
    r.reason = reason;
    r.error = text;
    return r;
}

ValidationResult ok()
{
    ValidationResult r;
    r.ok = true;
    return r;
}

ValidationResult semanticCheck(const QJsonObject& root, Project* out)
{
    const int schema = root.value(QStringLiteral("schemaVersion")).toInt(Project::kSchemaVersion);
    if (schema < 1)
        return fail(ValidationError::Semantic, QStringLiteral("schemaVersion %1 is invalid").arg(schema));
    if (schema > Project::kSchemaVersion) {
        return fail(ValidationError::SchemaTooNew,
                    QStringLiteral("project schema %1 is newer than this build (%2)")
                        .arg(schema)
                        .arg(Project::kSchemaVersion));
    }

    const auto checkArray = [&root](const char* key) -> ValidationResult {
        const auto v = root.value(QLatin1String(key));
        if (!v.isArray())
            return fail(ValidationError::MissingField,
                        QStringLiteral("missing %1 array").arg(QLatin1String(key)));
        return ok();
    };
    for (const char* key : { "tracks", "mediaPool", "markers" }) {
        const ValidationResult r = checkArray(key);
        if (!r.ok)
            return r;
    }

    const int sampleRate = root.value(QStringLiteral("sampleRate")).toInt(48000);
    if (sampleRate < 8000 || sampleRate > 768000)
        return fail(ValidationError::Semantic,
                    QStringLiteral("sampleRate %1 is out of range").arg(sampleRate));

    const Project p = Project::fromJson(root);
    QSet<QString> trackIds;
    QSet<QString> clipIds;
    QSet<QString> markerIds;
    QSet<QString> mediaIds;
    for (const MediaItem& m : p.mediaPool) {
        if (m.id.isEmpty() || mediaIds.contains(m.id))
            return fail(ValidationError::Semantic, QStringLiteral("invalid or duplicate media id"));
        mediaIds.insert(m.id);
        if (m.sampleRate <= 0 || m.frames < 0)
            return fail(ValidationError::Semantic,
                        QStringLiteral("media %1 has invalid geometry").arg(m.id));
    }
    int64_t prevMarker = std::numeric_limits<int64_t>::min();
    for (const Marker& mk : p.markers) {
        if (mk.id.isEmpty() || markerIds.contains(mk.id))
            return fail(ValidationError::Semantic, QStringLiteral("invalid or duplicate marker id"));
        markerIds.insert(mk.id);
        if (mk.sample < 0 || mk.sample < prevMarker)
            return fail(ValidationError::Semantic,
                        QStringLiteral("markers are not sorted by sample"));
        prevMarker = mk.sample;
    }
    for (const Track& t : p.tracks) {
        if (t.id.isEmpty() || trackIds.contains(t.id))
            return fail(ValidationError::Semantic, QStringLiteral("invalid or duplicate track id"));
        trackIds.insert(t.id);
        if (t.gain < 0.0 || t.gain > 4.0 || t.pan < -1.0 || t.pan > 1.0)
            return fail(ValidationError::Semantic,
                        QStringLiteral("track %1 has invalid parameters").arg(t.id));
        for (const Clip& c : t.clips) {
            if (c.id.isEmpty() || clipIds.contains(c.id))
                return fail(ValidationError::Semantic,
                            QStringLiteral("invalid or duplicate clip id"));
            clipIds.insert(c.id);
            if (c.timelineStart < 0 || c.sourceOffset < 0 || c.length < 0)
                return fail(ValidationError::Semantic,
                            QStringLiteral("clip %1 has a negative time").arg(c.id));
            if (c.fadeIn.length < 0 || c.fadeIn.length > c.length || c.fadeOut.length < 0
                || c.fadeOut.length > c.length)
                return fail(ValidationError::Semantic,
                            QStringLiteral("clip %1 fade escapes the clip").arg(c.id));
        }
        QSet<QString> laneIds;
        for (const AutomationLane& lane : t.automation) {
            if (lane.id.isEmpty() || laneIds.contains(lane.id))
                return fail(ValidationError::Semantic,
                            QStringLiteral("invalid or duplicate automation lane id"));
            laneIds.insert(lane.id);
            int64_t prevT = std::numeric_limits<int64_t>::min();
            for (const AutomationPoint& point : lane.points) {
                if (point.t < 0 || point.t <= prevT)
                    return fail(ValidationError::Semantic,
                                QStringLiteral("automation points are not sorted/unique"));
                prevT = point.t;
            }
        }
    }

    if (out)
        *out = p;
    return ok();
}

} // namespace

bool migrateProjectJson(QJsonObject* root, int currentVersion, QString* error)
{
    int version = root->value(QStringLiteral("schemaVersion")).toInt(currentVersion);
    if (version > currentVersion) {
        if (error)
            *error = QStringLiteral("project schema %1 is newer than this build (%2)")
                         .arg(version)
                         .arg(currentVersion);
        return false;
    }
    if (version < 1)
        version = 1;

    // Forward-only migrations. Each step must preserve unknown keys and must
    // never drop user data; `migrate_<from>_to_<to>` is the recorded step.
    // No intermediate schema exists yet, but the dispatcher is the contract
    // future versions must extend rather than bypass.
    while (version < currentVersion) {
        if (version != 1) {
            if (error)
                *error = QStringLiteral("no migration path from schema %1").arg(version);
            return false;
        }
        ++version; // migrate_1_to_2 will live here when schema 2 lands.
    }
    root->insert(QStringLiteral("schemaVersion"), currentVersion);
    return true;
}

ValidationResult validateProjectJson(const QByteArray& bytes, Project* out)
{
    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(bytes, &pe);
    if (pe.error != QJsonParseError::NoError)
        return fail(ValidationError::InvalidJson,
                    QStringLiteral("invalid JSON at offset %1: %2").arg(pe.offset).arg(pe.errorString()));
    if (!doc.isObject())
        return fail(ValidationError::InvalidJson, QStringLiteral("project root is not a JSON object"));
    return validateProjectJson(doc.object(), out);
}

ValidationResult validateProjectJson(const QJsonObject& root, Project* out)
{
    QJsonObject migrated = root;
    QString error;
    if (!migrateProjectJson(&migrated, Project::kSchemaVersion, &error)) {
        const int version = root.value(QStringLiteral("schemaVersion")).toInt(Project::kSchemaVersion);
        return fail(version > Project::kSchemaVersion ? ValidationError::SchemaTooNew
                                                      : ValidationError::Semantic,
                    error);
    }
    return semanticCheck(migrated, out);
}

} // namespace ses::core
