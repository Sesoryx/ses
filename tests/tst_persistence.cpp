// tst_persistence — project bundle, snapshot journal and session wiring (P3).
#include "core/commands/Commands.h"
#include "core/model/Project.h"
#include "core/model/ProjectModel.h"
#include "core/persistence/ProjectStore.h"
#include "core/persistence/ProjectValidation.h"
#include "core/persistence/SessionController.h"
#include "core/persistence/SnapshotJournal.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QtTest>

#include <limits>

using namespace ses::core;

namespace {

Project sampleProject()
{
    Project p;
    p.name = QStringLiteral("Demo");
    p.sampleRate = 48000;
    p.createdAt = 1000;
    p.modifiedAt = 2000;
    p.extras.insert(QStringLiteral("x-unknown"), QStringLiteral("preserved"));

    MediaItem m;
    m.id = QStringLiteral("m1");
    m.path = QStringLiteral("/audio/take.wav");
    m.contentHash = QStringLiteral("sha256:abc123");
    m.format = QStringLiteral("wav");
    m.sampleRate = 48000;
    m.channels = 2;
    m.frames = 96000;
    m.extras.insert(QStringLiteral("x-media"), 7);
    p.mediaPool.append(m);

    Track t;
    t.id = QStringLiteral("t1");
    t.name = QStringLiteral("VOX");
    t.color = QStringLiteral("#7aa2f7");
    t.gain = 0.9;
    t.pan = -0.2;
    t.abRouting = QStringLiteral("A");
    t.extras.insert(QStringLiteral("x-track"), true);
    FxInstance fx;
    fx.id = QStringLiteral("fx1");
    fx.type = QStringLiteral("eq3");
    fx.params = QJsonObject{ { QStringLiteral("mid"), -2.0 } };
    t.fxChain.append(fx);

    Clip c;
    c.id = QStringLiteral("c1");
    c.mediaId = m.id;
    c.name = QStringLiteral("take");
    c.timelineStart = 0;
    c.sourceOffset = 0;
    c.length = 96000;
    c.gain = 0.9;
    c.fadeIn = Fade{ 2400, QStringLiteral("equalPower"), {} };
    c.fadeOut = Fade{ 4800, QStringLiteral("sCurve"), {} };
    c.extras.insert(QStringLiteral("x-clip"), QStringLiteral("kept"));
    t.clips.append(c);

    AutomationLane lane;
    lane.id = QStringLiteral("a1");
    lane.target = QStringLiteral("track.gain");
    lane.defaultValue = 1.0;
    lane.points.append(AutomationPoint{ 0, 0.0, QStringLiteral("linear") });
    lane.points.append(AutomationPoint{ 48000, 1.0, QStringLiteral("linear") });
    t.automation.append(lane);
    p.tracks.append(t);

    p.markers.append(Marker{ QStringLiteral("mk1"), QStringLiteral("intro"), QStringLiteral("#e0af68"), 0, {} });
    p.ab.fader = 0.25;
    p.ab.mode = QStringLiteral("split");
    p.master.gain = 0.8;
    p.view.zoom = 120.0;
    p.view.theme = QStringLiteral("dark");
    return p;
}

QString hashOf(const Project& p)
{
    return ProjectStore::hashBytes(p.toCanonicalJson());
}

} // namespace

class TestPersistence : public QObject {
    Q_OBJECT

private slots:
    void saveReopenIdentity();
    void schemaTooNewRefused();
    void journalRecordsEveryCommand();
    void undoRedoMovesCursorOnly();
    void restoreSnapshotIsOneUndoStep();
    void corruptProjectFallsBackToJournal();
    void corruptObjectIsBoundedFailure();
    void crashRecoveryDetection();
    void lockContentionReadOnly();
    void autosaveRotation();
    void journalCapsAndGc();
    void mediaCopyAndRelink();
    void autoRelinkByHashOnLoad();
    void relinkCommandIsOneUndoStep();
    void relinkMacroIsOneStep();
    void diskFullClassification();
    void journalRejectsTraversalHash();
    void mediaHashGlobInjectionRejected();
    void validationRejectsHostileGeometry();
};

void TestPersistence::saveReopenIdentity()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString bundle = tmp.filePath(QStringLiteral("Demo.ego"));

    Project p = sampleProject();
    {
        ProjectStore store(bundle);
        QString error;
        QVERIFY(store.ensureLayout(&error));
        QCOMPARE(store.lock(&error), PersistStatus::Ok);
        QCOMPARE(store.save(p, &error), PersistStatus::Ok);
        store.unlock();
    }

    ProjectStore reopened(bundle);
    const LoadResult result = reopened.load();
    QCOMPARE(result.status, PersistStatus::Ok);
    QVERIFY(result.error.isEmpty());
    QVERIFY(!result.readOnly);
    QVERIFY(!result.recoveredFromJournal);
    QCOMPARE(result.missingMedia, QStringList{ QStringLiteral("/audio/take.wav") });
    QCOMPARE(result.project.toCanonicalJson(), p.toCanonicalJson());
    QCOMPARE(result.project.name, p.name);
    QCOMPARE(result.project.extras.value(QStringLiteral("x-unknown")).toString(), QStringLiteral("preserved"));
    QCOMPARE(result.project.tracks.first().clips.first().extras.value(QStringLiteral("x-clip")).toString(),
             QStringLiteral("kept"));
    reopened.unlock();

    // Same bytes on every read: the canonical form is stable.
    QFile disk(reopened.projectFile());
    QVERIFY(disk.open(QIODevice::ReadOnly));
    QCOMPARE(disk.readAll(), p.toCanonicalJson());
}

void TestPersistence::schemaTooNewRefused()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString bundle = tmp.filePath(QStringLiteral("New.ego"));
    ProjectStore store(bundle);
    QVERIFY(store.ensureLayout(nullptr));

    Project p = sampleProject();
    p.schemaVersion = Project::kSchemaVersion + 1;
    QCOMPARE(store.saveTo(p, store.projectFile(), nullptr), PersistStatus::Ok);

    const LoadResult result = store.load();
    QCOMPARE(result.status, PersistStatus::SchemaTooNew);
    QVERIFY(result.readOnly);
    QVERIFY(!result.error.isEmpty());
    store.unlock();
}

void TestPersistence::journalRecordsEveryCommand()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    ProjectModel model;
    const Project p = sampleProject();
    model.setProjectState(p);

    SessionController session(tmp.filePath(QStringLiteral("Journal.ego")), &model);
    QString error;
    QCOMPARE(session.createFrom(p, &error), PersistStatus::Ok);
    QVERIFY(session.isOpen());
    QVERIFY(!session.isReadOnly());
    QVERIFY(session.waitForIdle());
    QVERIFY(session.journal().count() >= 1);

    const auto check = [&]() -> bool {
        if (!session.waitForIdle(5000))
            return false;
        const int cursor = session.journal().cursor();
        if (cursor < 0 || cursor >= session.journal().count())
            return false;
        const QByteArray state = model.project().toCanonicalJson();
        if (session.journal().entries().at(cursor).hash != ProjectStore::hashBytes(state))
            return false;
        QByteArray raw;
        if (!session.journal().readObject(session.journal().entries().at(cursor).hash, &raw))
            return false;
        if (raw != state)
            return false;
        if (session.save() != PersistStatus::Ok)
            return false;
        QFile file(session.store().projectFile());
        if (!file.open(QIODevice::ReadOnly))
            return false;
        return file.readAll() == state;
    };

    QVERIFY(check());
    model.push(new SetTrackParamCommand(&model, QStringLiteral("t1"), TrackField::Gain, 0.55));
    QVERIFY(check());
    model.push(new SetClipGainCommand(&model, QStringLiteral("c1"), 0.31));
    QVERIFY(check());
    model.push(new MoveClipsCommand(&model,
        QMap<QString, ClipTrim>{ { QStringLiteral("c1"), ClipTrim{ 0, 96000, 24000 } } }));
    QVERIFY(check());
    QCOMPARE(session.journal().count(), 4);

    model.undoStack().undo();
    QVERIFY(check());
    QCOMPARE(session.journal().count(), 4); // undo must never delete history

    // A new command after undo truncates only the redo branch.
    model.push(new AddMarkerCommand(&model, Marker{ QStringLiteral("mk2"), QStringLiteral("outro"),
                                                    QStringLiteral("#ff0000"), 96000, {} }));
    QVERIFY(check());
    QCOMPARE(session.journal().count(), 4);
    QCOMPARE(session.journal().cursor(), 3);
    session.close();
}

void TestPersistence::undoRedoMovesCursorOnly()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    ProjectModel model;
    const Project p = sampleProject();
    model.setProjectState(p);

    SessionController session(tmp.filePath(QStringLiteral("Undo.ego")), &model);
    QCOMPARE(session.createFrom(p, nullptr), PersistStatus::Ok);
    model.push(new SetTrackParamCommand(&model, QStringLiteral("t1"), TrackField::Gain, 0.5));
    model.push(new SetClipGainCommand(&model, QStringLiteral("c1"), 0.4));
    model.push(new SetTrackParamCommand(&model, QStringLiteral("t1"), TrackField::Pan, 0.3));
    QVERIFY(session.waitForIdle());

    const int count = session.journal().count();
    QCOMPARE(session.journal().cursor(), count - 1);
    const QByteArray tip = session.journal().entryJson(count - 1);
    QCOMPARE(tip, model.project().toCanonicalJson());

    model.undoStack().undo();
    QVERIFY(session.waitForIdle());
    QCOMPARE(session.journal().count(), count);
    QCOMPARE(session.journal().cursor(), count - 2);
    QCOMPARE(session.journal().entryJson(session.journal().cursor()), model.project().toCanonicalJson());

    model.undoStack().undo();
    QVERIFY(session.waitForIdle());
    QCOMPARE(session.journal().cursor(), count - 3);

    model.undoStack().redo();
    QVERIFY(session.waitForIdle());
    QCOMPARE(session.journal().cursor(), count - 2);
    QCOMPARE(session.journal().count(), count);
    QCOMPARE(session.journal().entryJson(session.journal().cursor()), model.project().toCanonicalJson());
    session.close();
}

void TestPersistence::restoreSnapshotIsOneUndoStep()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    ProjectModel model;
    const Project p = sampleProject();
    model.setProjectState(p);

    SessionController session(tmp.filePath(QStringLiteral("Restore.ego")), &model);
    QCOMPARE(session.createFrom(p, nullptr), PersistStatus::Ok);
    model.push(new SetTrackParamCommand(&model, QStringLiteral("t1"), TrackField::Gain, 0.5));
    model.push(new SetClipGainCommand(&model, QStringLiteral("c1"), 0.4));
    QVERIFY(session.waitForIdle());

    const int stackBefore = model.undoStack().index();
    const int journalBefore = session.journal().count();
    const QByteArray target = session.journal().entryJson(1); // after the first command
    const QByteArray previous = session.journal().entryJson(journalBefore - 1);

    const int newIndex = session.restoreEntry(1);
    QCOMPARE(newIndex, stackBefore + 1); // exactly one undo step
    QCOMPARE(model.project().toCanonicalJson(), target);
    QVERIFY(session.waitForIdle());
    QCOMPARE(session.journal().count(), journalBefore + 1);
    QCOMPARE(session.journal().entryJson(session.journal().cursor()), target);

    model.undoStack().undo();
    QVERIFY(session.waitForIdle());
    QCOMPARE(model.project().toCanonicalJson(), previous);
    QCOMPARE(session.journal().entryJson(session.journal().cursor()), previous);
    QCOMPARE(session.journal().count(), journalBefore + 1);
    session.close();
}

void TestPersistence::corruptProjectFallsBackToJournal()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString bundle = tmp.filePath(QStringLiteral("Crash.ego"));
    ProjectModel model;
    const Project p = sampleProject();
    model.setProjectState(p);

    QByteArray latest;
    {
        SessionController session(bundle, &model);
        QCOMPARE(session.createFrom(p, nullptr), PersistStatus::Ok);
        model.push(new SetTrackParamCommand(&model, QStringLiteral("t1"), TrackField::Gain, 0.42));
        QVERIFY(session.waitForIdle());
        latest = model.project().toCanonicalJson();
        session.close();
    }

    QFile file(bundle + QStringLiteral("/project.json"));
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    file.write("{ this is not valid json");
    file.close();

    ProjectModel reloadedModel;
    SessionController reloaded(bundle, &reloadedModel);
    const LoadResult result = reloaded.load();
    QCOMPARE(result.status, PersistStatus::Ok);
    QVERIFY(result.recoveredFromJournal);
    QVERIFY(!result.recoveredHash.isEmpty());
    QCOMPARE(result.project.toCanonicalJson(), latest);
    QVERIFY(!reloaded.isReadOnly());

    reloadedModel.push(new SetClipGainCommand(&reloadedModel, QStringLiteral("c1"), 0.11));
    QVERIFY(reloaded.waitForIdle());
    reloaded.close();
}

void TestPersistence::corruptObjectIsBoundedFailure()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString bundle = tmp.filePath(QStringLiteral("Objects.ego"));
    ProjectStore store(bundle);
    QVERIFY(store.ensureLayout(nullptr));

    Project first = sampleProject();
    Project second = first;
    second.name = QStringLiteral("Second");
    int secondIndex = -1;
    {
        SnapshotJournal journal(bundle);
        QVERIFY(journal.open(nullptr));
        QVERIFY(journal.append(first, QStringLiteral("one"), 1) >= 0);
        secondIndex = journal.append(second, QStringLiteral("two"), 2);
        QVERIFY(secondIndex >= 0);
        journal.close();
    }

    SnapshotJournal probe(bundle);
    QVERIFY(probe.open(nullptr));
    QCOMPARE(probe.count(), 2);
    const QString newestPath = probe.objectPath(probe.entries().at(1).hash);
    probe.close();

    QFile object(newestPath);
    QVERIFY(object.open(QIODevice::WriteOnly | QIODevice::Truncate));
    object.write(QByteArray::fromHex("28b52ffd")); // valid zstd magic, no frame body
    object.close();

    SnapshotJournal reopened(bundle);
    QVERIFY(reopened.open(nullptr));
    QString error;
    QVERIFY(!reopened.validateEntry(1, &error));
    QVERIFY(!error.isEmpty());
    Project out;
    QVERIFY(!reopened.restoreTarget(1, &out, &error));
    QVERIFY(reopened.validateEntry(0, &error));
    QVERIFY(reopened.restoreTarget(0, &out, &error));
    QCOMPARE(out.toCanonicalJson(), first.toCanonicalJson());
    QVERIFY(!reopened.readObject(reopened.entries().at(1).hash, nullptr, &error));
    reopened.close();
}

void TestPersistence::crashRecoveryDetection()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString bundle = tmp.filePath(QStringLiteral("Recovery.ego"));
    const Project p = sampleProject();

    {
        ProjectStore store(bundle);
        QVERIFY(store.ensureLayout(nullptr));
        QCOMPARE(store.lock(nullptr), PersistStatus::Ok);
        store.beginSession(); // clear the clean-shutdown marker
        QCOMPARE(store.save(p, nullptr), PersistStatus::Ok);
        {
            SnapshotJournal journal(bundle);
            QVERIFY(journal.open(nullptr));
            QVERIFY(journal.append(p, QStringLiteral("Open project"), 0) >= 0);
            journal.close();
        }
        const QString autosave = store.writeAutosave(p, 0, nullptr);
        QVERIFY(!autosave.isEmpty());
        // Make the crash evidence deterministic: the journal/autosave are
        // strictly newer than the last project.json save.
        QFile saved(bundle + QStringLiteral("/project.json"));
        QVERIFY(saved.open(QIODevice::ReadWrite));
        QVERIFY(saved.setFileTime(QDateTime::currentDateTime().addSecs(-60),
                                  QFileDevice::FileModificationTime));
        saved.close();
        // Simulated crash: the lock is released without writing the marker.
        store.unlock();
    }

    ProjectStore reopened(bundle);
    const RecoveryInfo info = reopened.scanRecovery();
    QVERIFY(info.crashDetected);
    QVERIFY(!info.autosaves.isEmpty());
    QVERIFY(!info.journalHash.isEmpty());
    QVERIFY(info.journalTimestamp > 0);
    QVERIFY(!info.reason.isEmpty());

    const LoadResult autosave = reopened.loadAutosave(info.autosaves.first().path);
    QCOMPARE(autosave.status, PersistStatus::Ok);
    QCOMPARE(autosave.project.toCanonicalJson(), p.toCanonicalJson());
    QCOMPARE(autosave.recoveredHash, hashOf(p));

    QCOMPARE(reopened.load().status, PersistStatus::Ok);
    reopened.markCleanShutdown();
    reopened.unlock();

    ProjectStore clean(bundle);
    QVERIFY(!clean.scanRecovery().crashDetected);
}

void TestPersistence::lockContentionReadOnly()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString bundle = tmp.filePath(QStringLiteral("Lock.ego"));
    const Project p = sampleProject();

    ProjectStore owner(bundle);
    QVERIFY(owner.ensureLayout(nullptr));
    QCOMPARE(owner.lock(nullptr), PersistStatus::Ok);
    QCOMPARE(owner.save(p, nullptr), PersistStatus::Ok);

    ProjectStore contender(bundle);
    const LoadResult result = contender.load();
    QCOMPARE(result.status, PersistStatus::Ok); // readable, but...
    QVERIFY(result.readOnly); // ...not writable: the lock is held elsewhere
    QVERIFY(!result.error.isEmpty());
    QCOMPARE(result.project.toCanonicalJson(), p.toCanonicalJson());
    QCOMPARE(contender.save(p, nullptr), PersistStatus::Locked);
    contender.unlock();
    owner.unlock();

    ProjectStore late(bundle);
    const LoadResult ok = late.load();
    QCOMPARE(ok.status, PersistStatus::Ok);
    QVERIFY(!ok.readOnly);
    late.unlock();
}

void TestPersistence::autosaveRotation()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString bundle = tmp.filePath(QStringLiteral("Autosave.ego"));
    ProjectStore store(bundle);
    QVERIFY(store.ensureLayout(nullptr));
    QCOMPARE(store.lock(nullptr), PersistStatus::Ok);

    const Project p = sampleProject();
    QCOMPARE(store.save(p, nullptr), PersistStatus::Ok);
    for (int i = 1; i <= 5; ++i) {
        const QString path = store.writeAutosave(p, 1000 * i, nullptr);
        QVERIFY2(!path.isEmpty(), qPrintable(QStringLiteral("autosave %1").arg(i)));
    }
    const QVector<AutosaveCandidate> candidates = store.listAutosaves();
    QCOMPARE(candidates.size(), ProjectStore::kAutosaveGenerations);
    QCOMPARE(candidates.first().timestamp, qint64(5000));
    QCOMPARE(candidates.last().timestamp, qint64(3000));

    const LoadResult loaded = store.loadAutosave(candidates.first().path);
    QCOMPARE(loaded.status, PersistStatus::Ok);
    QCOMPARE(loaded.project.toCanonicalJson(), p.toCanonicalJson());
    QCOMPARE(loaded.recoveredHash, hashOf(p));
    store.unlock();
}

void TestPersistence::journalCapsAndGc()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());

    // Caps: the cursor entry is pinned while older entries are dropped.
    const QString capped = tmp.filePath(QStringLiteral("Capped.ego"));
    SnapshotJournal journal(capped);
    QVERIFY(journal.open(nullptr));
    JournalCaps caps;
    caps.maxEntries = 2;
    caps.maxBytes = 1 << 20;
    journal.setCaps(caps);

    Project v0 = sampleProject();
    Project v1 = v0; v1.name = QStringLiteral("v1");
    Project v2 = v0; v2.name = QStringLiteral("v2");
    Project v3 = v0; v3.name = QStringLiteral("v3");
    QVERIFY(journal.append(v0, QStringLiteral("v0"), 1) >= 0);
    QVERIFY(journal.append(v1, QStringLiteral("v1"), 2) >= 0);
    QVERIFY(journal.append(v2, QStringLiteral("v2"), 3) >= 0);
    QVERIFY(journal.append(v3, QStringLiteral("v3"), 4) >= 0);
    QCOMPARE(journal.count(), 2);
    QCOMPARE(journal.cursor(), 1);
    QString error;
    QVERIFY(journal.validateEntry(journal.cursor(), &error));
    QCOMPARE(journal.entryJson(journal.cursor()), v3.toCanonicalJson());
    QVERIFY(!journal.objectExists(hashOf(v0)));
    journal.close();

    // GC: a new command after undo truncates the redo branch and the orphaned
    // object is removed only after the explicit GC pass.
    const QString branch = tmp.filePath(QStringLiteral("Branch.ego"));
    SnapshotJournal redoJournal(branch);
    QVERIFY(redoJournal.open(nullptr));
    QVERIFY(redoJournal.append(v0, QStringLiteral("v0"), 1) >= 0);
    QVERIFY(redoJournal.append(v1, QStringLiteral("v1"), 2) >= 0);
    QCOMPARE(redoJournal.setCursor(0), 0);
    QVERIFY(redoJournal.append(v2, QStringLiteral("v2"), 3) >= 0);
    QCOMPARE(redoJournal.count(), 2);
    QVERIFY(redoJournal.objectExists(hashOf(v1)));
    QCOMPARE(redoJournal.garbageCollect(), 1);
    QVERIFY(!redoJournal.objectExists(hashOf(v1)));
    QVERIFY(redoJournal.objectExists(hashOf(v0)));
    QVERIFY(redoJournal.objectExists(hashOf(v2)));
    redoJournal.close();
}

void TestPersistence::mediaCopyAndRelink()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString bundle = tmp.filePath(QStringLiteral("Media.ego"));
    ProjectStore store(bundle);
    QVERIFY(store.ensureLayout(nullptr));
    QCOMPARE(store.lock(nullptr), PersistStatus::Ok);

    const QString source = tmp.filePath(QStringLiteral("take.wav"));
    QByteArray payload(64, 0x7f);
    payload.replace(0, 4, "RIFF");
    {
        QFile file(source);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(payload);
    }

    const MediaImport copy = store.copyMedia(source);
    QVERIFY2(copy.ok, qPrintable(copy.error));
    QVERIFY(copy.copied);
    QVERIFY(copy.contentHash.startsWith(QStringLiteral("sha256:")));
    QVERIFY(copy.storedPath.startsWith(QStringLiteral("media/")));
    QCOMPARE(copy.bytes, qint64(payload.size()));
    const QString copiedPath = store.resolveMediaPath(copy.storedPath);
    QVERIFY(QFileInfo::exists(copiedPath));
    QFile copied(copiedPath);
    QVERIFY(copied.open(QIODevice::ReadOnly));
    QCOMPARE(copied.readAll(), payload);

    // Content-addressed dedup: a second import publishes nothing new.
    const MediaImport again = store.copyMedia(source);
    QVERIFY(again.ok);
    QVERIFY(!again.copied);
    QCOMPARE(again.contentHash, copy.contentHash);
    QCOMPARE(again.storedPath, copy.storedPath);
    QCOMPARE(store.findMediaByHash(copy.contentHash), copy.storedPath);
    QCOMPARE(store.mediaPathForHash(copy.contentHash), copy.storedPath);

    const MediaImport ref = store.referenceMedia(source);
    QVERIFY(ref.ok);
    QVERIFY(!ref.copied);
    QCOMPARE(ref.contentHash, copy.contentHash);
    QCOMPARE(ref.storedPath, QFileInfo(source).absoluteFilePath());

    Project p;
    MediaItem m;
    m.id = QStringLiteral("m1");
    m.path = copiedPath;
    m.contentHash = copy.contentHash;
    m.sampleRate = 48000;
    m.frames = 64;
    p.mediaPool.append(m);
    QVERIFY(store.missingMedia(p).isEmpty());
    QVERIFY(QFile::remove(copiedPath));
    QCOMPARE(store.missingMedia(p), QStringList{ copiedPath });
    store.unlock();
}

void TestPersistence::autoRelinkByHashOnLoad()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString bundle = tmp.filePath(QStringLiteral("Relink.ego"));
    ProjectStore store(bundle);
    QVERIFY(store.ensureLayout(nullptr));
    QCOMPARE(store.lock(nullptr), PersistStatus::Ok);

    const QString source = tmp.filePath(QStringLiteral("take.wav"));
    {
        QFile file(source);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QByteArray(32, 0x11));
    }
    const MediaImport copy = store.copyMedia(source);
    QVERIFY2(copy.ok, qPrintable(copy.error));

    Project p;
    MediaItem m;
    m.id = QStringLiteral("m1");
    m.path = QStringLiteral("/nowhere/take.wav"); // gone; bytes still live in media/
    m.contentHash = copy.contentHash;
    m.sampleRate = 48000;
    m.frames = 32;
    p.mediaPool.append(m);
    QString error;
    QCOMPARE(store.save(p, &error), PersistStatus::Ok);
    store.unlock();

    ProjectStore reopened(bundle);
    const LoadResult result = reopened.load();
    QCOMPARE(result.status, PersistStatus::Ok);
    QVERIFY(result.missingMedia.isEmpty());
    QCOMPARE(result.project.mediaPool.size(), 1);
    const QString expected = reopened.resolveMediaPath(copy.storedPath);
    QCOMPARE(result.project.mediaPool.first().path, expected);
    QVERIFY(QFileInfo::exists(expected));
    reopened.unlock();
}

void TestPersistence::relinkCommandIsOneUndoStep()
{
    ProjectModel model;
    model.setProjectState(sampleProject());
    model.undoStack().clear();

    model.push(new RelinkMediaCommand(&model, QStringLiteral("m1"),
                                      QStringLiteral("/relinked/take.wav")));
    QCOMPARE(model.project().mediaById(QStringLiteral("m1"))->path,
             QStringLiteral("/relinked/take.wav"));
    QVERIFY(model.undoStack().canUndo());
    model.undoStack().undo();
    QCOMPARE(model.project().mediaById(QStringLiteral("m1"))->path, QStringLiteral("/audio/take.wav"));
    model.undoStack().redo();
    QCOMPARE(model.project().mediaById(QStringLiteral("m1"))->path,
             QStringLiteral("/relinked/take.wav"));
}

void TestPersistence::relinkMacroIsOneStep()
{
    Project p = sampleProject();
    MediaItem second;
    second.id = QStringLiteral("m2");
    second.path = QStringLiteral("/audio/second.wav");
    second.contentHash = QStringLiteral("sha256:def456");
    second.sampleRate = 48000;
    second.frames = 32;
    p.mediaPool.append(second);

    ProjectModel model;
    model.setProjectState(p);
    model.undoStack().clear();

    auto* macro = new QUndoCommand(QStringLiteral("Relink media"));
    new RelinkMediaCommand(&model, QStringLiteral("m1"), QStringLiteral("/new/one.wav"),
                           QString(), macro);
    new RelinkMediaCommand(&model, QStringLiteral("m2"), QStringLiteral("/new/two.wav"),
                           QString(), macro);
    model.push(macro);
    QCOMPARE(model.undoStack().count(), 1);
    QCOMPARE(model.project().mediaById(QStringLiteral("m1"))->path, QStringLiteral("/new/one.wav"));
    QCOMPARE(model.project().mediaById(QStringLiteral("m2"))->path, QStringLiteral("/new/two.wav"));
    model.undoStack().undo();
    QCOMPARE(model.project().mediaById(QStringLiteral("m1"))->path, QStringLiteral("/audio/take.wav"));
    QCOMPARE(model.project().mediaById(QStringLiteral("m2"))->path, QStringLiteral("/audio/second.wav"));
    model.undoStack().redo();
    QCOMPARE(model.project().mediaById(QStringLiteral("m1"))->path, QStringLiteral("/new/one.wav"));
    QCOMPARE(model.project().mediaById(QStringLiteral("m2"))->path, QStringLiteral("/new/two.wav"));
}

void TestPersistence::diskFullClassification()
{
    QCOMPARE(ProjectStore::classifyIoError(QStringLiteral("No space left on device")),
             PersistStatus::DiskFull);
    QCOMPARE(ProjectStore::classifyIoError(QStringLiteral("write failed: ENOSPC")),
             PersistStatus::DiskFull);
    QCOMPARE(ProjectStore::classifyIoError(QStringLiteral("Permission denied")),
             PersistStatus::PermissionDenied);
    QCOMPARE(ProjectStore::classifyIoError(QStringLiteral("Read-only file system")),
             PersistStatus::PermissionDenied);
    QCOMPARE(ProjectStore::classifyIoError(QStringLiteral("some transient failure")),
             PersistStatus::IoError);
}

void TestPersistence::journalRejectsTraversalHash()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString bundle = tmp.filePath(QStringLiteral("Hostile.ego"));
    {
        ProjectStore store(bundle);
        QVERIFY(store.ensureLayout(nullptr));
    }

    // A real, valid entry so the journal has a known-good tip.
    const Project original = sampleProject();
    {
        SnapshotJournal journal(bundle);
        QVERIFY(journal.open(nullptr));
        QVERIFY(journal.append(original, QStringLiteral("one"), 1) >= 0);
        journal.close();
    }

    // Inject an entry whose "hash" is a path, as a hostile index.json would.
    const QString indexPath = bundle + QStringLiteral("/history/index.json");
    QFile index(indexPath);
    QVERIFY(index.open(QIODevice::ReadOnly));
    QJsonObject root = QJsonDocument::fromJson(index.readAll()).object();
    index.close();
    QJsonArray entries = root.value(QStringLiteral("entries")).toArray();
    const QString hostile = QStringLiteral("../../../../../../etc/passwd");
    QJsonObject evil;
    evil.insert(QStringLiteral("seq"), 99);
    evil.insert(QStringLiteral("commandSeq"), 99);
    evil.insert(QStringLiteral("hash"), hostile);
    evil.insert(QStringLiteral("parentHash"), QString());
    evil.insert(QStringLiteral("label"), QStringLiteral("hostile"));
    evil.insert(QStringLiteral("ts"), 1);
    evil.insert(QStringLiteral("rawSize"), 16);
    entries.append(evil);
    root.insert(QStringLiteral("entries"), entries);
    root.insert(QStringLiteral("cursor"), entries.size() - 1);
    QVERIFY(index.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QVERIFY(index.write(QJsonDocument(root).toJson()) > 0);
    index.close();

    SnapshotJournal reopened(bundle);
    QVERIFY(reopened.open(nullptr));
    QCOMPARE(reopened.count(), 1); // the hostile entry was dropped at load
    QString error;
    QVERIFY(!reopened.readObject(hostile, nullptr, &error));
    QVERIFY(!error.isEmpty());
    QCOMPARE(reopened.objectPath(hostile), QString());
    // The valid entry still restores.
    Project out;
    QVERIFY(reopened.restoreTarget(0, &out, &error));
    QCOMPARE(out.toCanonicalJson(), original.toCanonicalJson());
    reopened.close();
}

void TestPersistence::mediaHashGlobInjectionRejected()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    ProjectStore store(tmp.filePath(QStringLiteral("Glob.ego")));
    QVERIFY(store.ensureLayout(nullptr));

    QFile planted(store.mediaDir() + QStringLiteral("/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.wav"));
    QVERIFY(planted.open(QIODevice::WriteOnly));
    planted.write("not audio");
    planted.close();

    // A hash field is never a glob: wildcards, traversal and short digests
    // must all resolve to "not found" instead of matching planted files.
    QCOMPARE(store.findMediaByHash(QStringLiteral("*")), QString());
    QCOMPARE(store.findMediaByHash(QStringLiteral("sha256:*")), QString());
    QCOMPARE(store.findMediaByHash(QStringLiteral("../../*")), QString());
    QCOMPARE(store.findMediaByHash(QStringLiteral("sha256:abc123")), QString());
    QCOMPARE(store.findMediaByHash(QStringLiteral("sha256:") + QString(64, QLatin1Char('b'))),
             QString());
    // A real digest still resolves (the guard is a format check, not a ban).
    QCOMPARE(store.findMediaByHash(QStringLiteral("sha256:") + QString(64, QLatin1Char('a'))),
             QStringLiteral("media/") + QString(64, QLatin1Char('a')) + QStringLiteral(".wav"));
}

void TestPersistence::validationRejectsHostileGeometry()
{
    // The baseline fixture is valid.
    QVERIFY(validateProjectJson(sampleProject().toCanonicalJson(), nullptr).ok);

    Project p = sampleProject();
    Clip& clip = p.tracks.first().clips.first();
    clip.timelineStart = 1;
    clip.length = std::numeric_limits<int64_t>::max();
    ValidationResult v = validateProjectJson(p.toCanonicalJson(), nullptr);
    QVERIFY(!v.ok);
    QCOMPARE(v.reason, ValidationError::Semantic);

    // A clip that ends after the 24-hour project limit is refused.
    p = sampleProject();
    p.tracks.first().clips.first().timelineStart =
        int64_t(p.sampleRate) * 24 * 60 * 60;
    p.tracks.first().clips.first().length = 1;
    QVERIFY(!validateProjectJson(p.toCanonicalJson(), nullptr).ok);

    // Non-finite automation is refused even before it can reach the mixer.
    p = sampleProject();
    p.tracks.first().automation.first().points.first().value =
        std::numeric_limits<double>::infinity();
    QVERIFY(!validateProjectJson(p.toJson(), nullptr).ok);

    // Out-of-range JSON numbers are clamped during parsing (never UB) and
    // then rejected as semantic errors.
    QJsonObject huge = sampleProject().toJson();
    huge.insert(QStringLiteral("schemaVersion"), 1.0e300);
    QCOMPARE(validateProjectJson(huge, nullptr).reason, ValidationError::SchemaTooNew);

    huge = sampleProject().toJson();
    QJsonArray tracks = huge.value(QStringLiteral("tracks")).toArray();
    QJsonObject track = tracks.first().toObject();
    QJsonArray clips = track.value(QStringLiteral("clips")).toArray();
    QJsonObject clipObj = clips.first().toObject();
    clipObj.insert(QStringLiteral("timelineStart"), 1.0e300);
    clips[0] = clipObj;
    track.insert(QStringLiteral("clips"), clips);
    tracks[0] = track;
    huge.insert(QStringLiteral("tracks"), tracks);
    QCOMPARE(validateProjectJson(huge, nullptr).reason, ValidationError::Semantic);
}

QTEST_GUILESS_MAIN(TestPersistence)
#include "tst_persistence.moc"
