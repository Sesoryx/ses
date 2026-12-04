// tst_core — headless gate for the data layer (DESIGN.md §13).
#include "core/commands/Commands.h"
#include "core/media/AudioBuffer.h"
#include "core/media/MediaCache.h"
#include "core/media/StreamingCache.h"
#include "core/media/StreamingRing.h"
#include "core/media/MediaProbe.h"
#include "core/model/Project.h"
#include "core/model/ProjectModel.h"
#include "core/persistence/Settings.h"
#include "core/render/Automation.h"
#include "core/render/FadeCurve.h"
#include "core/render/Fx.h"
#include "core/render/RenderPlan.h"
#include "core/render/RenderPlanBuilder.h"

#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRandomGenerator>
#include <QSet>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtEndian>
#include <QtTest>

#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>

using namespace ses::core;

namespace {

bool writeFloatWav(const QString& path, const QVector<float>& samples)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return false;
    const auto put16 = [&file](uint16_t value) {
        char bytes[2];
        qToLittleEndian(value, bytes);
        return file.write(bytes, sizeof(bytes)) == sizeof(bytes);
    };
    const auto put32 = [&file](uint32_t value) {
        char bytes[4];
        qToLittleEndian(value, bytes);
        return file.write(bytes, sizeof(bytes)) == sizeof(bytes);
    };
    const uint32_t dataSize = uint32_t(samples.size() * sizeof(float));
    if (file.write("RIFF", 4) != 4 || !put32(36 + dataSize) || file.write("WAVEfmt ", 8) != 8
        || !put32(16) || !put16(3) || !put16(1) || !put32(48000) || !put32(192000)
        || !put16(4) || !put16(32) || file.write("data", 4) != 4 || !put32(dataSize))
        return false;
    for (float sample : samples) {
        uint32_t bits;
        std::memcpy(&bits, &sample, sizeof(bits));
        if (!put32(bits))
            return false;
    }
    return file.error() == QFile::NoError;
}

Project sampleProject()
{
    Project p;
    p.name = QStringLiteral("Demo");
    MediaItem m;
    m.id = QStringLiteral("m1");
    m.path = QStringLiteral("media/vox.wav");
    m.contentHash = QStringLiteral("sha256:abc");
    m.sampleRate = 48000;
    m.channels = 1;
    m.frames = 240000;
    m.format = QStringLiteral("wav");
    p.mediaPool.append(m);

    Track t;
    t.id = QStringLiteral("t1");
    t.name = QStringLiteral("VOX");
    t.color = QStringLiteral("#7aa2f7");
    t.gain = 0.9;
    t.pan = -0.2;
    t.abRouting = QStringLiteral("A");
    FxInstance fx;
    fx.id = QStringLiteral("fx1");
    fx.type = QStringLiteral("eq3");
    fx.params = QJsonObject{ { QStringLiteral("low"), 0.0 }, { QStringLiteral("mid"), -2.0 } };
    t.fxChain.append(fx);
    Clip c;
    c.id = QStringLiteral("c1");
    c.mediaId = QStringLiteral("m1");
    c.name = QStringLiteral("vox");
    c.timelineStart = 4800;
    c.sourceOffset = 4800;
    c.length = 192000;
    c.gain = 0.9;
    c.fadeIn = Fade{ 2400, QStringLiteral("equalPower"), {} };
    c.fadeOut = Fade{ 4800, QStringLiteral("sCurve"), {} };
    t.clips.append(c);
    AutomationLane lane;
    lane.id = QStringLiteral("a1");
    lane.target = QStringLiteral("track.gain");
    lane.points.append(AutomationPoint{ 0, 0.0, QStringLiteral("linear") });
    lane.points.append(AutomationPoint{ 48000, 1.0, QStringLiteral("linear") });
    t.automation.append(lane);
    p.tracks.append(t);

    p.markers.append(Marker{ QStringLiteral("mk1"), QStringLiteral("intro"), QStringLiteral("#e0af68"), 0, {} });
    p.ab.fader = 0.25;
    p.ab.mode = QStringLiteral("split");
    p.ab.busB.fxChain.append(FxInstance{ QStringLiteral("fxB"), QStringLiteral("comp"), true, {}, {} });
    return p;
}

} // namespace

class TestCore : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { QStandardPaths::setTestModeEnabled(true); }

    void jsonRoundTrip()
    {
        const Project p = sampleProject();
        const QJsonObject a = p.toJson();
        const Project q = Project::fromJson(a);
        QCOMPARE(q.toJson(), a);
        QCOMPARE(q.tracks.size(), 1);
        QCOMPARE(q.tracks[0].clips[0].fadeIn.curve, QStringLiteral("equalPower"));
        QCOMPARE(q.ab.mode, QStringLiteral("split"));
    }

    void unknownKeysPreserved()
    {
        QJsonObject o = sampleProject().toJson();
        o.insert(QStringLiteral("futureFeature"), QJsonObject{ { QStringLiteral("x"), 42 } });
        QJsonArray tracks = o.value(QStringLiteral("tracks")).toArray();
        QJsonObject t = tracks[0].toObject();
        t.insert(QStringLiteral("futureTrackKey"), QStringLiteral("keep"));
        QJsonArray clips = t.value(QStringLiteral("clips")).toArray();
        QJsonObject c = clips[0].toObject();
        c.insert(QStringLiteral("futureClipKey"), true);
        clips[0] = c;
        t.insert(QStringLiteral("clips"), clips);
        tracks[0] = t;
        o.insert(QStringLiteral("tracks"), tracks);

        const Project p = Project::fromJson(o);
        const QJsonObject back = p.toJson();
        QCOMPARE(back.value(QStringLiteral("futureFeature")).toObject().value(QStringLiteral("x")).toInt(), 42);
        QCOMPARE(back.value(QStringLiteral("tracks")).toArray()[0].toObject().value(QStringLiteral("futureTrackKey")).toString(), QStringLiteral("keep"));
        QCOMPARE(back.value(QStringLiteral("tracks")).toArray()[0].toObject()
                     .value(QStringLiteral("clips")).toArray()[0].toObject()
                     .value(QStringLiteral("futureClipKey")).toBool(), true);
    }

    void fadeGolden()
    {
        const double ps[] = { 0.0, 0.25, 0.5, 0.75, 1.0 };
        const double linIn[] = { 0, 0.25, 0.5, 0.75, 1 };
        const double eqIn[] = { 0, 0.3826834324, 0.7071067812, 0.9238795325, 1 };
        const double expIn[] = { 0, 0.0625, 0.25, 0.5625, 1 };
        const double sIn[] = { 0, 0.15625, 0.5, 0.84375, 1 };
        for (int i = 0; i < 5; ++i) {
            const double p = ps[i];
            QVERIFY(std::abs(fadeInGain(FadeCurveType::Linear, p) - linIn[i]) < 1e-9);
            QVERIFY(std::abs(fadeInGain(FadeCurveType::EqualPower, p) - eqIn[i]) < 1e-9);
            QVERIFY(std::abs(fadeInGain(FadeCurveType::Exp, p) - expIn[i]) < 1e-9);
            QVERIFY(std::abs(fadeInGain(FadeCurveType::SCurve, p) - sIn[i]) < 1e-9);
            // Out curves mirror in curves (complementary crossfade sums ~constant).
            QVERIFY(std::abs(fadeOutGain(FadeCurveType::Linear, p) - linIn[4 - i]) < 1e-9);
            QVERIFY(std::abs(fadeOutGain(FadeCurveType::EqualPower, p) - eqIn[4 - i]) < 1e-9);
            QVERIFY(std::abs(fadeOutGain(FadeCurveType::Exp, p) - expIn[4 - i]) < 1e-9);
            QVERIFY(std::abs(fadeOutGain(FadeCurveType::SCurve, p) - sIn[4 - i]) < 1e-9);
        }
        // Equal-power crossfade: sin²+cos² = 1 at every point.
        for (double p = 0; p <= 1.0; p += 0.1) {
            const double a = fadeInGain(FadeCurveType::EqualPower, p);
            const double b = fadeOutGain(FadeCurveType::EqualPower, p);
            QVERIFY(std::abs(a * a + b * b - 1.0) < 1e-9);
        }
    }

    void splitInvariant()
    {
        ProjectModel m;
        MediaItem media;
        media.id = QStringLiteral("m");
        media.frames = 1000;
        m.addMedia(media);
        Track t;
        t.id = QStringLiteral("t");
        m.insertTrack(0, t);
        Clip c;
        c.id = QStringLiteral("c");
        c.mediaId = QStringLiteral("m");
        c.timelineStart = 100;
        c.sourceOffset = 50;
        c.length = 600;
        m.insertClip(QStringLiteral("t"), 0, c);
        const QJsonObject before = m.project().toJson();

        m.push(new SplitClipsCommand(&m, QStringLiteral("c"), 400));
        QCOMPARE(m.project().clipCount(), 2);
        const Track& tt = m.project().tracks[0];
        QCOMPARE(tt.clips[0].length, 300);
        QCOMPARE(tt.clips[0].sourceOffset, 50);
        QCOMPARE(tt.clips[0].timelineStart, 100);
        QCOMPARE(tt.clips[1].timelineStart, 400);
        QCOMPARE(tt.clips[1].sourceOffset, 350);
        QCOMPARE(tt.clips[1].length, 300);

        m.undoStack().undo();
        QCOMPARE(m.project().toJson(), before);
        m.undoStack().redo();
        QCOMPARE(m.project().clipCount(), 2);

        // Out-of-bounds split is a no-op.
        auto* invalid = new SplitClipsCommand(&m, QStringLiteral("c"), 50);
        QVERIFY(!invalid->isValid());
        delete invalid;
    }

    void trimClamp()
    {
        ProjectModel m;
        MediaItem media;
        media.id = QStringLiteral("m");
        media.frames = 1000;
        m.addMedia(media);
        Track t;
        t.id = QStringLiteral("t");
        m.insertTrack(0, t);
        Clip c;
        c.id = QStringLiteral("c");
        c.mediaId = QStringLiteral("m");
        c.length = 500;
        m.insertClip(QStringLiteral("t"), 0, c);

        m.setClipTrim(QStringLiteral("c"), ClipTrim{ -5, 5000, -10 });
        const ClipTrim tr = m.clipTrim(QStringLiteral("c"));
        QCOMPARE(tr.sourceOffset, 0);
        QCOMPARE(tr.timelineStart, 0);
        QCOMPARE(tr.length, 1000);
    }

    void trimUndoRestoresFades()
    {
        ProjectModel m;
        MediaItem media;
        media.id = QStringLiteral("m");
        media.frames = 1000;
        m.addMedia(media);
        Track t;
        t.id = QStringLiteral("t");
        m.insertTrack(0, t);
        Clip c;
        c.id = QStringLiteral("c");
        c.mediaId = QStringLiteral("m");
        c.length = 800;
        c.fadeIn = Fade{ 600, QStringLiteral("linear"), {} };
        c.fadeOut = Fade{ 700, QStringLiteral("exp"), {} };
        m.insertClip(QStringLiteral("t"), 0, c);

        m.push(new TrimClipCommand(&m, QStringLiteral("c"), ClipTrim{ 0, 300, 0 }));
        QCOMPARE(m.project().clipById(QStringLiteral("c"))->fadeIn.length, 300);
        QCOMPARE(m.project().clipById(QStringLiteral("c"))->fadeOut.length, 300);
        m.push(new TrimClipCommand(&m, QStringLiteral("c"), ClipTrim{ 0, 750, 0 }));
        QCOMPARE(m.undoStack().count(), 1);
        QCOMPARE(m.project().clipById(QStringLiteral("c"))->fadeIn.length, 600);
        QCOMPARE(m.project().clipById(QStringLiteral("c"))->fadeOut.length, 700);

        m.undoStack().undo();
        QCOMPARE(m.project().clipById(QStringLiteral("c"))->fadeIn.length, 600);
        QCOMPARE(m.project().clipById(QStringLiteral("c"))->fadeOut.length, 700);

        m.undoStack().redo();
        QCOMPARE(m.project().clipById(QStringLiteral("c"))->fadeIn.length, 600);
        QCOMPARE(m.project().clipById(QStringLiteral("c"))->fadeOut.length, 700);
    }

    void undoRedoExact()
    {
        ProjectModel m;
        MediaItem media;
        media.id = QStringLiteral("m");
        media.frames = 48000;
        m.addMedia(media); // media pool setup precedes the command sequence
        const QJsonObject initial = m.project().toJson();
        Track t;
        t.id = QStringLiteral("t");
        m.push(new AddTrackCommand(&m, t));
        Clip c;
        c.id = QStringLiteral("c");
        c.mediaId = QStringLiteral("m");
        c.length = 24000;
        m.push(new AddClipCommand(&m, QStringLiteral("t"), c));
        m.push(new TrimClipCommand(&m, QStringLiteral("c"), ClipTrim{ 100, 20000, 500 }));
        m.push(new SetClipGainCommand(&m, QStringLiteral("c"), 0.5));
        m.push(new SetFadeCommand(&m, QStringLiteral("c"), true, Fade{ 1000, QStringLiteral("exp"), {} }));
        m.push(new SetAbFaderCommand(&m, 0.8));
        m.push(new SetAbRoutingCommand(&m, QStringLiteral("t"), QStringLiteral("B")));
        const QJsonObject final = m.project().toJson();

        while (m.undoStack().canUndo())
            m.undoStack().undo();
        QCOMPARE(m.project().toJson(), initial);
        while (m.undoStack().canRedo())
            m.undoStack().redo();
        QCOMPARE(m.project().toJson(), final);
    }

    void removeCommandsIgnoreDuplicateAndMissingIds()
    {
        ProjectModel m;
        Track track;
        track.id = QStringLiteral("t");
        m.insertTrack(0, track);
        Clip clip;
        clip.id = QStringLiteral("c");
        clip.length = 100;
        m.insertClip(track.id, 0, clip);

        m.push(new RemoveClipsCommand(&m, { QStringLiteral("c"), QStringLiteral("c") }));
        QCOMPARE(m.project().clipCount(), 0);
        m.undoStack().undo();
        QCOMPARE(m.project().clipCount(), 1);

        m.push(new RemoveTrackCommand(&m, QStringLiteral("missing")));
        QCOMPARE(m.project().tracks.size(), 1);
        m.undoStack().undo();
        QCOMPARE(m.project().tracks.size(), 1);
        QCOMPARE(m.project().tracks.first().id, QStringLiteral("t"));
    }

    void dragCoalescing()
    {
        ProjectModel m;
        Track t;
        t.id = QStringLiteral("t");
        m.insertTrack(0, t);
        Clip c;
        c.id = QStringLiteral("c");
        c.length = 1000;
        m.insertClip(QStringLiteral("t"), 0, c);
        const ClipTrim original = m.clipTrim(QStringLiteral("c"));

        for (int i = 1; i <= 50; ++i)
            m.push(new TrimClipCommand(&m, QStringLiteral("c"), ClipTrim{ 0, 1000, i * 10 }));
        QCOMPARE(m.undoStack().count(), 1); // one drag = one undo step
        QCOMPARE(m.clipTrim(QStringLiteral("c")).timelineStart, 500);
        m.undoStack().undo();
        QCOMPARE(m.clipTrim(QStringLiteral("c")), original);
    }

    void commandCatalogUndoRedoExact()
    {
        ProjectModel m;
        MediaItem media;
        media.id = QStringLiteral("m");
        media.frames = 96000;
        m.addMedia(media);
        Track ta;
        ta.id = QStringLiteral("ta");
        m.insertTrack(0, ta);
        Track tb;
        tb.id = QStringLiteral("tb");
        m.insertTrack(1, tb);
        Clip c1;
        c1.id = QStringLiteral("c1");
        c1.mediaId = media.id;
        c1.timelineStart = 0;
        c1.length = 48000;
        m.insertClip(QStringLiteral("ta"), 0, c1);
        Clip c2;
        c2.id = QStringLiteral("c2");
        c2.mediaId = media.id;
        c2.timelineStart = 24000; // overlaps c1 by 24000
        c2.length = 48000;
        m.insertClip(QStringLiteral("ta"), 1, c2);
        AutomationLane lane;
        lane.id = QStringLiteral("lane");
        lane.target = QStringLiteral("track.gain");
        lane.points.append(AutomationPoint{ 0, 0.5, QStringLiteral("linear") });
        m.project().trackById(QStringLiteral("ta"))->automation.append(lane);
        const QJsonObject initial = m.project().toJson();

        // One of every P2 command that was missing from the v1 catalog.
        m.push(new ReorderTracksCommand(&m, QStringLiteral("tb"), 0));
        m.push(new SlipClipCommand(&m, QStringLiteral("c1"), 4800));
        auto* crossfade = new CreateCrossfadeCommand(&m, QStringLiteral("c1"), QStringLiteral("c2"));
        QVERIFY(crossfade->isValid());
        m.push(crossfade);
        FxInstance fx;
        fx.id = QStringLiteral("fxN");
        fx.type = QStringLiteral("comp");
        m.push(new AddFxCommand(&m, QStringLiteral("ta"), fx, 1));
        m.push(new SetFxParamCommand(&m, QStringLiteral("ta"), QStringLiteral("fxN"),
                                     QStringLiteral("thresh"), -12.0));
        m.push(new RemoveFxCommand(&m, QStringLiteral("ta"), QStringLiteral("fxN")));
        m.push(new AddAutomationPointCommand(&m, QStringLiteral("ta"), QStringLiteral("lane"),
            QStringLiteral("track.gain"), 1.0, AutomationPoint{ 24000, 0.8, QStringLiteral("exp") }));
        m.push(new AddAutomationPointCommand(&m, QStringLiteral("ta"), QStringLiteral("newlane"),
            QStringLiteral("track.pan"), 0.0, AutomationPoint{ 0, 1.0, QStringLiteral("linear") }));
        // Moving onto an occupied t displaces the point there; undo restores both.
        auto* moved = new MoveAutomationPointCommand(&m, QStringLiteral("ta"), QStringLiteral("lane"),
            24000, AutomationPoint{ 0, 0.9, QStringLiteral("linear") });
        QVERIFY(moved->isValid());
        m.push(moved);
        m.push(new RemoveAutomationPointsCommand(&m, QStringLiteral("ta"), QStringLiteral("lane"),
                                                 QList<int64_t>{ 0, 99999 })); // 99999 is absent, ignored
        BusChain chain;
        chain.gain = 0.5;
        chain.fxChain.append(FxInstance{ QStringLiteral("fxB"), QStringLiteral("limiter"), true, {}, {} });
        m.push(new SetBusChainCommand(&m, true, chain));
        m.push(new AddMarkerCommand(&m, Marker{ QStringLiteral("mkN"), QStringLiteral("verse"),
                                                QStringLiteral("#e0af68"), 4800, {} }));
        const QJsonObject final = m.project().toJson();

        while (m.undoStack().canUndo())
            m.undoStack().undo();
        QCOMPARE(m.project().toJson(), initial);
        while (m.undoStack().canRedo())
            m.undoStack().redo();
        QCOMPARE(m.project().toJson(), final);
    }

    void newCommandDragCoalescing()
    {
        ProjectModel m;
        Track t;
        t.id = QStringLiteral("t");
        m.insertTrack(0, t);
        Clip c;
        c.id = QStringLiteral("c");
        c.timelineStart = 0;
        c.length = 1000;
        m.insertClip(QStringLiteral("t"), 0, c);
        Clip c2;
        c2.id = QStringLiteral("c2");
        c2.timelineStart = 500; // overlaps c by 500
        c2.length = 1000;
        m.insertClip(QStringLiteral("t"), 1, c2);
        FxInstance fx;
        fx.id = QStringLiteral("fx");
        fx.type = QStringLiteral("eq3");
        m.addFx(QStringLiteral("t"), 0, fx);
        AutomationLane lane;
        lane.id = QStringLiteral("lane");
        lane.target = QStringLiteral("track.gain");
        lane.points.append(AutomationPoint{ 0, 0.0, QStringLiteral("linear") });
        lane.points.append(AutomationPoint{ 100, 0.5, QStringLiteral("linear") });
        lane.points.append(AutomationPoint{ 200, 1.0, QStringLiteral("linear") });
        m.project().trackById(QStringLiteral("t"))->automation.append(lane);
        const QJsonObject initial = m.project().toJson();

        // Slip drags coalesce into one step — and never merge with a trim.
        for (int i = 1; i <= 50; ++i)
            m.push(new SlipClipCommand(&m, QStringLiteral("c"), i * 10));
        QCOMPARE(m.undoStack().count(), 1);
        QCOMPARE(m.clipTrim(QStringLiteral("c")).sourceOffset, 500);
        m.push(new TrimClipCommand(&m, QStringLiteral("c"), ClipTrim{ 0, 900, 0 }));
        QCOMPARE(m.undoStack().count(), 2);
        m.undoStack().undo();
        QCOMPARE(m.clipTrim(QStringLiteral("c")), (ClipTrim{ 500, 1000, 0 })); // trim undone, slip still applied
        m.undoStack().undo();
        QCOMPARE(m.clipTrim(QStringLiteral("c")), (ClipTrim{ 0, 1000, 0 })); // slip undone
        QCOMPARE(m.project().toJson(), initial);

        // FX parameter drags coalesce per key; a fresh key vanishes on undo.
        m.push(new SetFxParamCommand(&m, QStringLiteral("t"), QStringLiteral("fx"),
                                     QStringLiteral("gain"), 1.0));
        m.push(new SetFxParamCommand(&m, QStringLiteral("t"), QStringLiteral("fx"),
                                     QStringLiteral("gain"), 2.5));
        QCOMPARE(m.undoStack().count(), 1);
        QCOMPARE(m.fxCopy(QStringLiteral("t"), QStringLiteral("fx")).params.value(QStringLiteral("gain")).toDouble(), 2.5);
        m.undoStack().undo();
        QVERIFY(!m.fxCopy(QStringLiteral("t"), QStringLiteral("fx")).params.contains(QStringLiteral("gain")));

        // Automation point drags coalesce into one step; points displaced along
        // the way come back on undo.
        m.push(new MoveAutomationPointCommand(&m, QStringLiteral("t"), QStringLiteral("lane"), 0,
            AutomationPoint{ 100, 0.1, QStringLiteral("linear") })); // displaces the point at 100
        m.push(new MoveAutomationPointCommand(&m, QStringLiteral("t"), QStringLiteral("lane"), 100,
            AutomationPoint{ 200, 0.2, QStringLiteral("linear") })); // displaces the point at 200
        m.push(new MoveAutomationPointCommand(&m, QStringLiteral("t"), QStringLiteral("lane"), 200,
            AutomationPoint{ 300, 0.3, QStringLiteral("linear") }));
        QCOMPARE(m.undoStack().count(), 1);
        m.undoStack().undo();
        QVERIFY(m.automationPoint(QStringLiteral("t"), QStringLiteral("lane"), 0, nullptr));
        QVERIFY(m.automationPoint(QStringLiteral("t"), QStringLiteral("lane"), 100, nullptr));
        QVERIFY(m.automationPoint(QStringLiteral("t"), QStringLiteral("lane"), 200, nullptr));
        AutomationPoint restored;
        QVERIFY(m.automationPoint(QStringLiteral("t"), QStringLiteral("lane"), 100, &restored));
        QCOMPARE(restored.value, 0.5); // the displaced original, not the drag value

        // Crossfade drags coalesce for the same clip pair.
        m.push(new CreateCrossfadeCommand(&m, QStringLiteral("c"), QStringLiteral("c2"),
                                          QStringLiteral("linear")));
        m.push(new CreateCrossfadeCommand(&m, QStringLiteral("c"), QStringLiteral("c2"),
                                          QStringLiteral("equalPower")));
        QCOMPARE(m.undoStack().count(), 1);
        QCOMPARE(m.clipCopy(QStringLiteral("c")).fadeOut.curve, QStringLiteral("equalPower"));

        while (m.undoStack().canUndo())
            m.undoStack().undo();
        QCOMPARE(m.project().toJson(), initial);
    }

    void createCrossfadeIsValidOnlyForRealOverlaps()
    {
        ProjectModel m;
        MediaItem media;
        media.id = QStringLiteral("m");
        media.frames = 96000;
        m.addMedia(media);
        Track t;
        t.id = QStringLiteral("t");
        m.insertTrack(0, t);
        Track other;
        other.id = QStringLiteral("other");
        m.insertTrack(1, other);
        Clip a;
        a.id = QStringLiteral("a");
        a.mediaId = media.id;
        a.timelineStart = 0;
        a.length = 48000;
        m.insertClip(QStringLiteral("t"), 0, a);
        Clip b;
        b.id = QStringLiteral("b");
        b.mediaId = media.id;
        b.timelineStart = 24000; // overlap [24000, 48000) = 24000 frames
        b.length = 48000;
        m.insertClip(QStringLiteral("t"), 1, b);
        Clip far;
        far.id = QStringLiteral("far");
        far.mediaId = media.id;
        far.timelineStart = 200000;
        far.length = 1000;
        m.insertClip(QStringLiteral("other"), 0, far);
        Clip d;
        d.id = QStringLiteral("d");
        d.mediaId = media.id;
        d.timelineStart = 24000; // overlaps `a`, but on another track
        d.length = 48000;
        m.insertClip(QStringLiteral("other"), 1, d);
        const QJsonObject initial = m.project().toJson();

        // No overlap, cross-track and self pairs are honest no-ops.
        const CreateCrossfadeCommand disjoint(&m, QStringLiteral("a"), QStringLiteral("far"));
        QVERIFY(!disjoint.isValid());
        const CreateCrossfadeCommand crossTrack(&m, QStringLiteral("a"), QStringLiteral("d"));
        QVERIFY(!crossTrack.isValid());
        const CreateCrossfadeCommand same(&m, QStringLiteral("a"), QStringLiteral("a"));
        QVERIFY(!same.isValid());

        // The real one sets complementary fades over the overlap.
        m.push(new CreateCrossfadeCommand(&m, QStringLiteral("a"), QStringLiteral("b"),
                                          QStringLiteral("equalPower")));
        QCOMPARE(m.clipCopy(QStringLiteral("a")).fadeOut.length, 24000);
        QCOMPARE(m.clipCopy(QStringLiteral("a")).fadeOut.curve, QStringLiteral("equalPower"));
        QCOMPARE(m.clipCopy(QStringLiteral("b")).fadeIn.length, 24000);
        QCOMPARE(m.clipCopy(QStringLiteral("b")).fadeIn.curve, QStringLiteral("equalPower"));
        m.undoStack().undo();
        QCOMPARE(m.project().toJson(), initial);
    }

    void fxCommandsRestoreChainExactly()
    {
        ProjectModel m;
        Track t;
        t.id = QStringLiteral("t");
        m.insertTrack(0, t);
        FxInstance a;
        a.id = QStringLiteral("a");
        a.type = QStringLiteral("gain");
        FxInstance b;
        b.id = QStringLiteral("b");
        b.type = QStringLiteral("eq3");
        m.addFx(QStringLiteral("t"), 0, a);
        m.addFx(QStringLiteral("t"), 1, b);
        const QJsonObject initial = m.project().toJson();
        const auto chainIds = [&m]() {
            QStringList ids;
            for (const FxInstance& fx : m.project().trackById(QStringLiteral("t"))->fxChain)
                ids.append(fx.id);
            return ids;
        };

        FxInstance c;
        c.id = QStringLiteral("c");
        c.type = QStringLiteral("comp");
        m.push(new AddFxCommand(&m, QStringLiteral("t"), c, 1));
        QCOMPARE(chainIds(), QStringList({ QStringLiteral("a"), QStringLiteral("c"), QStringLiteral("b") }));
        m.push(new RemoveFxCommand(&m, QStringLiteral("t"), QStringLiteral("a")));
        QCOMPARE(chainIds(), QStringList({ QStringLiteral("c"), QStringLiteral("b") }));

        // Undo restores the chain position, not just membership.
        m.undoStack().undo();
        QCOMPARE(chainIds(), QStringList({ QStringLiteral("a"), QStringLiteral("c"), QStringLiteral("b") }));
        m.undoStack().undo();
        QCOMPARE(chainIds(), QStringList({ QStringLiteral("a"), QStringLiteral("b") }));
        QCOMPARE(m.project().toJson(), initial);

        // RemoveFx of a missing id is an honest no-op.
        const RemoveFxCommand missing(&m, QStringLiteral("t"), QStringLiteral("nope"));
        QVERIFY(!missing.isValid());
    }

    void reorderAndMarkerCommandsAreExact()
    {
        ProjectModel m;
        for (int i = 0; i < 3; ++i) {
            Track t;
            t.id = QStringLiteral("t%1").arg(i);
            m.insertTrack(i, t);
        }
        const QJsonObject initial = m.project().toJson();

        m.push(new ReorderTracksCommand(&m, QStringLiteral("t2"), 0));
        QCOMPARE(m.project().tracks[0].id, QStringLiteral("t2"));
        QCOMPARE(m.project().tracks[1].id, QStringLiteral("t0"));
        m.push(new ReorderTracksCommand(&m, QStringLiteral("t2"), 99)); // clamps to the end
        QCOMPARE(m.project().tracks[2].id, QStringLiteral("t2"));

        // Markers at equal samples keep insertion order (undo is exact).
        m.push(new AddMarkerCommand(&m, Marker{ QStringLiteral("mk1"), QStringLiteral("a"),
                                                QStringLiteral("#fff"), 100, {} }));
        m.push(new AddMarkerCommand(&m, Marker{ QStringLiteral("mk2"), QStringLiteral("b"),
                                                QStringLiteral("#fff"), 100, {} }));
        QCOMPARE(m.project().markers.size(), 2);
        QCOMPARE(m.project().markers[0].id, QStringLiteral("mk1"));
        QCOMPARE(m.project().markers[1].id, QStringLiteral("mk2"));

        while (m.undoStack().canUndo())
            m.undoStack().undo();
        QCOMPARE(m.project().toJson(), initial);

        // A missing track is an honest no-op.
        const ReorderTracksCommand missing(&m, QStringLiteral("missing"), 0);
        QVERIFY(!missing.isValid());
    }

    void randomCommandConsistency()
    {
        ProjectModel m;
        MediaItem media;
        media.id = QStringLiteral("m");
        media.frames = 96000;
        m.addMedia(media);
        for (int i = 0; i < 2; ++i) {
            Track t;
            t.id = QStringLiteral("t%1").arg(i);
            m.insertTrack(i, t);
            Clip c;
            c.id = QStringLiteral("c%1").arg(i);
            c.mediaId = media.id;
            c.timelineStart = i * 10000;
            c.length = 20000;
            c.fadeIn = Fade{ 1000, QStringLiteral("equalPower"), {} };
            c.fadeOut = Fade{ 2000, QStringLiteral("sCurve"), {} };
            m.insertClip(t.id, 0, c);
        }

        QRandomGenerator rng(0x5e5u); // Failures must be exactly reproducible.
        QVector<QJsonObject> history{ m.project().toJson() };
        int nextTrack = 2;
        int nextClip = 2;
        int nextFx = 0;
        int nextMarker = 0;

        const auto addTrack = [&]() -> QUndoCommand* {
            Track t;
            t.id = QStringLiteral("t%1").arg(nextTrack++);
            t.name = QStringLiteral("Track %1").arg(nextTrack);
            return new AddTrackCommand(&m, t, rng.bounded(m.project().tracks.size() + 1));
        };
        const auto addClip = [&]() -> QUndoCommand* {
            const auto& tracks = m.project().tracks;
            const QString trackId = tracks[rng.bounded(tracks.size())].id;
            Clip c;
            c.id = QStringLiteral("c%1").arg(nextClip++);
            c.mediaId = media.id;
            c.timelineStart = rng.bounded(100000);
            c.sourceOffset = rng.bounded(80000);
            c.length = rng.bounded(1, int(media.frames - c.sourceOffset + 1));
            c.fadeIn = Fade{ int64_t(rng.bounded(int(c.length + 1))), QStringLiteral("linear"), {} };
            return new AddClipCommand(&m, trackId, c);
        };
        const auto checkState = [&](int step, const char* action) {
            const QString context = QStringLiteral("step %1 (%2)").arg(step).arg(QString::fromLatin1(action));
            const QJsonObject state = m.project().toJson();
            QVERIFY2(state == history[m.undoStack().index()], qPrintable(context + QStringLiteral(": wrong history state")));
            QVERIFY2(Project::fromJson(state).toJson() == state,
                     qPrintable(context + QStringLiteral(": JSON round-trip changed the state")));

            QSet<QString> trackIds;
            QSet<QString> clipIds;
            QSet<QString> markerIds;
            int64_t prevMarker = std::numeric_limits<int64_t>::min();
            for (const Track& t : m.project().tracks) {
                QVERIFY2(!t.id.isEmpty() && !trackIds.contains(t.id),
                         qPrintable(context + QStringLiteral(": duplicate/empty track id")));
                trackIds.insert(t.id);
                QVERIFY2(t.gain >= 0.0 && t.gain <= 4.0 && t.pan >= -1.0 && t.pan <= 1.0,
                         qPrintable(context + QStringLiteral(": invalid track parameters")));
                for (const Clip& c : t.clips) {
                    QVERIFY2(!c.id.isEmpty() && !clipIds.contains(c.id),
                             qPrintable(context + QStringLiteral(": duplicate/empty clip id")));
                    clipIds.insert(c.id);
                    QVERIFY2(c.mediaId == media.id && c.timelineStart >= 0 && c.sourceOffset >= 0
                                 && c.length >= 0 && c.sourceOffset + c.length <= media.frames,
                             qPrintable(context + QStringLiteral(": clip escaped media bounds")));
                    QVERIFY2(c.fadeIn.length >= 0 && c.fadeIn.length <= c.length
                                 && c.fadeOut.length >= 0 && c.fadeOut.length <= c.length,
                             qPrintable(context + QStringLiteral(": fade escaped clip bounds")));
                }
                QSet<QString> fxIds;
                for (const FxInstance& fx : t.fxChain) {
                    QVERIFY2(!fx.id.isEmpty() && !fxIds.contains(fx.id),
                             qPrintable(context + QStringLiteral(": duplicate/empty fx id")));
                    fxIds.insert(fx.id);
                }
                QSet<QString> laneIds;
                for (const AutomationLane& lane : t.automation) {
                    QVERIFY2(!lane.id.isEmpty() && !laneIds.contains(lane.id),
                             qPrintable(context + QStringLiteral(": duplicate/empty automation lane id")));
                    laneIds.insert(lane.id);
                    int64_t prevT = std::numeric_limits<int64_t>::min();
                    for (const AutomationPoint& p : lane.points) {
                        QVERIFY2(p.t > prevT,
                                 qPrintable(context + QStringLiteral(": automation points not sorted/unique")));
                        prevT = p.t;
                    }
                }
            }
            for (const Marker& mk : m.project().markers) {
                QVERIFY2(!mk.id.isEmpty() && !markerIds.contains(mk.id),
                         qPrintable(context + QStringLiteral(": duplicate/empty marker id")));
                markerIds.insert(mk.id);
                QVERIFY2(mk.sample >= prevMarker,
                         qPrintable(context + QStringLiteral(": markers not sorted by sample")));
                prevMarker = mk.sample;
            }
            QCOMPARE(m.project().clipCount(), clipIds.size());
        };

        for (int step = 0; step < 600; ++step) {
            auto& stack = m.undoStack();
            // Deterministically visit both directions and then branch after undo.
            if (step % 13 == 9 && stack.canUndo()) {
                stack.undo();
                checkState(step, "undo");
                continue;
            }
            if (step % 13 == 10 && stack.canRedo()) {
                stack.redo();
                checkState(step, "redo");
                continue;
            }

            const int previousIndex = stack.index();
            if (m.project().tracks.isEmpty()) {
                m.push(addTrack());
            } else if (m.project().clipCount() == 0) {
                m.push(addClip());
            } else {
                QStringList clipIds;
                for (const auto& t : m.project().tracks)
                    for (const auto& c : t.clips)
                        clipIds.append(c.id);
                const QString clipId = clipIds[rng.bounded(clipIds.size())];
                const QString trackId = m.trackIdOfClip(clipId);
                const ClipTrim tr = m.clipTrim(clipId);

                switch (rng.bounded(23)) {
                case 0:
                    m.push(new TrimClipCommand(&m, clipId,
                        ClipTrim{ rng.bounded(-2000, 100000), rng.bounded(-1000, 40000),
                                  rng.bounded(-5000, 120000) }));
                    break;
                case 1:
                    m.push(new MoveClipsCommand(&m,
                        QMap<QString, ClipTrim>{ { clipId, { tr.sourceOffset, tr.length,
                            rng.bounded(-5000, 120000) } } }));
                    break;
                case 2:
                    m.push(new SetClipGainCommand(&m, clipId, rng.bounded(-100, 501) / 100.0));
                    break;
                case 3:
                    m.push(new SetFadeCommand(&m, clipId, rng.bounded(2) == 0,
                        Fade{ rng.bounded(-1000, 50000), QStringLiteral("exp"), {} }));
                    break;
                case 4:
                    if (tr.length > 1) {
                        auto* split = new SplitClipsCommand(&m, clipId,
                            tr.timelineStart + rng.bounded(1, int(tr.length)));
                        if (split->isValid())
                            m.push(split);
                        else
                            delete split;
                    }
                    break;
                case 5:
                    m.push(new RemoveClipsCommand(&m, { clipId, clipId }));
                    break;
                case 6:
                    m.push(addClip());
                    break;
                case 7:
                    m.push(addTrack());
                    break;
                case 8:
                    m.push(new RemoveTrackCommand(&m, trackId));
                    break;
                case 9:
                    m.push(new SetTrackParamCommand(&m, trackId, TrackField::Gain,
                                                    rng.bounded(-100, 501) / 100.0));
                    break;
                case 10:
                    if (rng.bounded(2) == 0)
                        m.push(new SetAbFaderCommand(&m, rng.bounded(-100, 201) / 100.0));
                    else
                        m.push(new SetAbModeCommand(&m, rng.bounded(2) == 0
                            ? QStringLiteral("split") : QStringLiteral("invalid")));
                    break;
                case 11:
                    m.push(new SetAbRoutingCommand(&m, trackId, rng.bounded(2) == 0
                        ? QStringLiteral("A") : QStringLiteral("both")));
                    break;
                case 12:
                    m.push(new SlipClipCommand(&m, clipId, rng.bounded(-5000, 100000)));
                    break;
                case 13:
                    m.push(new ReorderTracksCommand(&m, trackId,
                                                    rng.bounded(int(m.project().tracks.size()))));
                    break;
                case 14: {
                    const Track* tr = m.project().trackById(trackId);
                    QStringList sameTrack;
                    for (const Clip& clip : tr->clips)
                        sameTrack.append(clip.id);
                    if (sameTrack.size() > 1) {
                        const QString otherId = sameTrack[rng.bounded(sameTrack.size())];
                        auto* xf = new CreateCrossfadeCommand(&m, clipId, otherId,
                            rng.bounded(2) == 0 ? QStringLiteral("equalPower")
                                                : QStringLiteral("linear"));
                        if (xf->isValid())
                            m.push(xf);
                        else
                            delete xf;
                    }
                    break;
                }
                case 15: {
                    FxInstance fx;
                    fx.id = QStringLiteral("fx%1").arg(nextFx++);
                    fx.type = QStringLiteral("comp");
                    m.push(new AddFxCommand(&m, trackId, fx, rng.bounded(4)));
                    break;
                }
                case 16: {
                    const Track* tr = m.project().trackById(trackId);
                    if (!tr->fxChain.isEmpty())
                        m.push(new RemoveFxCommand(&m, trackId,
                                                   tr->fxChain[rng.bounded(tr->fxChain.size())].id));
                    break;
                }
                case 17: {
                    const Track* tr = m.project().trackById(trackId);
                    if (!tr->fxChain.isEmpty()) {
                        const QString fxId = tr->fxChain[rng.bounded(tr->fxChain.size())].id;
                        const QString key = rng.bounded(2) == 0 ? QStringLiteral("gain")
                                                                : QStringLiteral("thresh");
                        m.push(new SetFxParamCommand(&m, trackId, fxId, key,
                                                     rng.bounded(-200, 201) / 10.0));
                    }
                    break;
                }
                case 18:
                    m.push(new AddAutomationPointCommand(&m, trackId,
                        QStringLiteral("lane%1").arg(rng.bounded(2)),
                        rng.bounded(2) == 0 ? QStringLiteral("track.gain")
                                            : QStringLiteral("track.pan"),
                        1.0, AutomationPoint{ rng.bounded(100000),
                                              rng.bounded(0, 201) / 100.0,
                                              QStringLiteral("exp") }));
                    break;
                case 19: {
                    struct PointRef {
                        QString trackId;
                        QString laneId;
                        int64_t at;
                    };
                    QVector<PointRef> points;
                    for (const Track& tr : m.project().tracks)
                        for (const AutomationLane& lane : tr.automation)
                            for (const AutomationPoint& p : lane.points)
                                points.append({ tr.id, lane.id, p.t });
                    if (!points.isEmpty()) {
                        const PointRef pick = points[rng.bounded(points.size())];
                        auto* mv = new MoveAutomationPointCommand(&m, pick.trackId, pick.laneId,
                            pick.at, AutomationPoint{ rng.bounded(-1000, 100000),
                                                      rng.bounded(0, 201) / 100.0,
                                                      QStringLiteral("linear") });
                        if (mv->isValid())
                            m.push(mv);
                        else
                            delete mv;
                    }
                    break;
                }
                case 20: {
                    struct LaneRef {
                        QString trackId;
                        QString laneId;
                        QVector<int64_t> at;
                    };
                    QVector<LaneRef> lanes;
                    for (const Track& tr : m.project().tracks)
                        for (const AutomationLane& lane : tr.automation)
                            if (!lane.points.isEmpty()) {
                                LaneRef ref{ tr.id, lane.id, {} };
                                for (const AutomationPoint& p : lane.points)
                                    if (rng.bounded(2) == 0)
                                        ref.at.append(p.t);
                                lanes.append(ref);
                            }
                    if (!lanes.isEmpty()) {
                        const LaneRef pick = lanes[rng.bounded(lanes.size())];
                        if (!pick.at.isEmpty())
                            m.push(new RemoveAutomationPointsCommand(&m, pick.trackId,
                                                                     pick.laneId, pick.at));
                    }
                    break;
                }
                case 21: {
                    BusChain chain;
                    chain.gain = rng.bounded(0, 201) / 100.0;
                    if (rng.bounded(2) == 0) {
                        FxInstance fx;
                        fx.id = QStringLiteral("bfx%1").arg(nextFx++);
                        fx.type = QStringLiteral("limiter");
                        chain.fxChain.append(fx);
                    }
                    m.push(new SetBusChainCommand(&m, rng.bounded(2) == 0, chain));
                    break;
                }
                case 22:
                    m.push(new AddMarkerCommand(&m, Marker{ QStringLiteral("mk%1").arg(nextMarker++),
                                                            QStringLiteral("m"),
                                                            QStringLiteral("#e0af68"),
                                                            rng.bounded(100000), {} }));
                    break;
                }
            }

            const int index = m.undoStack().index();
            const QJsonObject state = m.project().toJson();
            QCOMPARE(m.undoStack().count(), index); // push() always discards the redo tail
            if (index == previousIndex) {
                // A merged command replaces the expected state at the current position.
                history.resize(index + 1);
                history[index] = state;
            } else {
                QCOMPARE(index, previousIndex + 1);
                history.resize(index);
                history.append(state);
            }
            QCOMPARE(m.undoStack().count() + 1, history.size());
            checkState(step, "push/merge");
        }

        while (m.undoStack().canUndo()) {
            m.undoStack().undo();
            checkState(600, "full undo");
        }
        QCOMPARE(m.project().toJson(), history.first());
        while (m.undoStack().canRedo()) {
            m.undoStack().redo();
            checkState(601, "full redo");
        }
        QCOMPARE(m.project().toJson(), history.last());
    }

    void settingsNormalize()
    {
        Settings s;
        s.theme = QStringLiteral("bogus");
        s.uiScale = 99.0;
        QVERIFY(s.save());
        const Settings loaded = Settings::load();
        QCOMPARE(loaded.theme, QStringLiteral("system"));
        QCOMPARE(loaded.uiScale, 1.6);

        // Unknown keys survive the round-trip.
        QJsonObject o = loaded.toJson();
        o.insert(QStringLiteral("futureSetting"), 7);
        QFile f(Settings::filePath());
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(QJsonDocument(o).toJson());
        f.close();
        QCOMPARE(Settings::load().toJson().value(QStringLiteral("futureSetting")).toInt(), 7);

        o.insert(QStringLiteral("schemaVersion"), Settings::kSchemaVersion + 1);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(QJsonDocument(o).toJson());
        f.close();
        const Settings newer = Settings::load();
        QCOMPARE(newer.schemaVersion, Settings::kSchemaVersion + 1);
        QCOMPARE(newer.toJson().value(QStringLiteral("schemaVersion")).toInt(), Settings::kSchemaVersion + 1);
    }

    void floatWavPeaksSanitizeNonFiniteAndOutOfRangeSamples()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.path() + QStringLiteral("/float.wav");
        const QVector<float> samples{ std::numeric_limits<float>::quiet_NaN(),
                                      std::numeric_limits<float>::infinity(), 3.0f, -3.0f };
        QVERIFY(writeFloatWav(path, samples));
        const MediaInfo info = probeWav(path);
        QVERIFY2(info.ok, qPrintable(info.error));

        // Peak LODs are folded from the decode stream in one pass (P1 task 5);
        // the sanitize/clamp contract ported from computeWavPeaks is asserted
        // on the builder at a 1-frame span (per-sample buckets), and end to end
        // through decodeFile in tst_engine.
        PeakBuilder builder(1);
        for (float sample : samples)
            builder.pushFrame(sample, sample);
        const PeakPyramid pyramid = builder.finish();
        QVERIFY(pyramid.valid());
        const PeakLevel& peaks = pyramid.levels.first();
        QCOMPARE(peaks.samplesPerBucket, 1);
        QCOMPARE(peaks.min.size(), samples.size());
        for (int i = 0; i < peaks.min.size(); ++i) {
            QVERIFY(std::isfinite(peaks.min[i]));
            QVERIFY(std::isfinite(peaks.max[i]));
            QVERIFY(peaks.min[i] >= -1.0f);
            QVERIFY(peaks.max[i] <= 1.0f);
        }
        QCOMPARE(peaks.min[0], 0.0f);
        QCOMPARE(peaks.max[0], 0.0f);
        QCOMPARE(peaks.min[1], 0.0f);
        QCOMPARE(peaks.max[1], 0.0f);
        QCOMPARE(peaks.min[2], 1.0f);
        QCOMPARE(peaks.max[3], -1.0f);
    }

    void wavProbeValidatesFixtures()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.path() + QStringLiteral("/tone.wav");
        QVERIFY(writeTestWav(path, 1.0, 48000, 2));
        QVERIFY(!writeTestWav(dir.path() + QStringLiteral("/invalid.wav"),
                              std::numeric_limits<double>::quiet_NaN(), 48000, 2));
        QVERIFY(!writeTestWav(dir.path() + QStringLiteral("/invalid.wav"), 1.0, 48000, 3));
        const MediaInfo info = probeWav(path);
        QVERIFY2(info.ok, qPrintable(info.error));
        QCOMPARE(info.sampleRate, 48000);
        QCOMPARE(info.channels, 2);
        QCOMPARE(info.frames, 48000);

        // Non-WAV is reported honestly, not guessed.
        QFile bad(dir.path() + QStringLiteral("/fake.wav"));
        QVERIFY(bad.open(QIODevice::WriteOnly));
        bad.write("not a riff file at all");
        bad.close();
        QVERIFY(!probeWav(bad.fileName()).ok);

        // Reject a truncated chunk rather than accepting its declared format.
        QFile truncated(dir.path() + QStringLiteral("/truncated.wav"));
        QVERIFY(truncated.open(QIODevice::WriteOnly));
        truncated.write("RIFF", 4);
        const auto write32 = [](QFile& file, uint32_t value) {
            char bytes[4];
            qToLittleEndian(value, bytes);
            file.write(bytes, 4);
        };
        write32(truncated, 0);
        truncated.write("WAVEdata", 8);
        write32(truncated, 64); // Declares 64 bytes, but no payload follows.
        truncated.close();
        const MediaInfo malformed = probeWav(truncated.fileName());
        QVERIFY(!malformed.ok);

        // A float WAV cannot claim more frames than its data chunk contains.
        QFile badFact(dir.path() + QStringLiteral("/bad-fact.wav"));
        QVERIFY(badFact.open(QIODevice::WriteOnly));
        badFact.write("RIFF", 4);
        write32(badFact, 0); // patched below with full RIFF size
        badFact.write("WAVEfmt ", 8);
        write32(badFact, 16);
        char fmt[16] = {};
        qToLittleEndian(uint16_t(3), fmt);
        qToLittleEndian(uint16_t(1), fmt + 2);
        qToLittleEndian(uint32_t(48000), fmt + 4);
        qToLittleEndian(uint32_t(192000), fmt + 8);
        qToLittleEndian(uint16_t(4), fmt + 12);
        qToLittleEndian(uint16_t(32), fmt + 14);
        badFact.write(fmt, sizeof(fmt));
        badFact.write("fact", 4);
        write32(badFact, 4);
        write32(badFact, 10);
        badFact.write("data", 4);
        write32(badFact, 4);
        write32(badFact, 0);
        badFact.seek(4);
        char riffSize[4];
        qToLittleEndian(uint32_t(badFact.size() - 8), riffSize);
        badFact.write(riffSize, 4);
        badFact.close();
        const MediaInfo invalidFrames = probeWav(badFact.fileName());
        QVERIFY(!invalidFrames.ok);
        QVERIFY(invalidFrames.error.contains(QStringLiteral("frame count")));
    }

    void peakPyramidFoldsLodsInOnePass()
    {
        // 1124 frames at a 256-frame base: level 0 holds 5 buckets, each level
        // above folds two of the level below; the tail must not vanish at any
        // LOD (levels end 5, 3, 2, 1 — the top bucket covers the whole signal).
        PeakBuilder builder(256);
        const int frames = 256 * 4 + 100;
        for (int i = 0; i < frames; ++i) {
            const float v = i % 2 == 0 ? 0.5f : -0.25f;
            builder.pushFrame(v, v);
        }
        const PeakPyramid pyramid = builder.finish();
        QVERIFY(pyramid.valid());
        QCOMPARE(pyramid.levels.size(), 4);
        const int expectedBuckets[] = { 5, 3, 2, 1 };
        for (int k = 0; k < pyramid.levels.size(); ++k) {
            const PeakLevel& level = pyramid.levels[k];
            QCOMPARE(level.samplesPerBucket, int64_t(256) << k);
            QCOMPARE(level.min.size(), expectedBuckets[k]);
            for (int b = 0; b < level.min.size(); ++b) {
                QCOMPARE(level.min[b], -0.25f);
                QCOMPARE(level.max[b], 0.5f);
            }
        }

        // pickLevel: the coarsest level whose buckets still fit one pixel
        // column; never finer, never past the top.
        QCOMPARE(pyramid.pickLevel(1).samplesPerBucket, int64_t(256));
        QCOMPARE(pyramid.pickLevel(300).samplesPerBucket, int64_t(256));
        QCOMPARE(pyramid.pickLevel(600).samplesPerBucket, int64_t(512));
        QCOMPARE(pyramid.pickLevel(1124).samplesPerBucket, int64_t(1024));
        QCOMPARE(pyramid.pickLevel(100000).samplesPerBucket, int64_t(2048));
    }

    void mediaCachePinsHoldsAndEvicts()
    {
        MediaCache cache;
        const auto makeBuffer = [] {
            auto buffer = std::make_shared<AudioBuffer>();
            buffer->frames = 1;
            return buffer;
        };
        cache.insert(QStringLiteral("a"), makeBuffer());
        QCOMPARE(cache.size(), 1);
        QVERIFY(cache.contains(QStringLiteral("a")));
        QVERIFY(cache.find(QStringLiteral("a")));
        QCOMPARE(cache.pinnedCount(), 0);

        // (a) A live holder keeps the arena — never evict under a reference.
        {
            auto held = cache.find(QStringLiteral("a"));
            QVERIFY(held);
            QCOMPARE(cache.evict(std::chrono::milliseconds(0)), 0);
            QVERIFY(cache.contains(QStringLiteral("a")));
        }
        // Pinned buffers survive even unreferenced (the project-open default).
        cache.pin(QStringLiteral("a"));
        QCOMPARE(cache.pinnedCount(), 1);
        QCOMPARE(cache.evict(std::chrono::milliseconds(0)), 0);
        QVERIFY(cache.contains(QStringLiteral("a")));
        cache.unpin(QStringLiteral("a"));
        // (b) Unpinned + unreferenced + past the grace → evicted.
        QCOMPARE(cache.evict(std::chrono::milliseconds(0)), 1);
        QCOMPARE(cache.size(), 0);

        // The reclaim grace must actually pass first.
        cache.insert(QStringLiteral("b"), makeBuffer());
        QCOMPARE(cache.evict(std::chrono::hours(1)), 0);
        QVERIFY(cache.contains(QStringLiteral("b")));
        // pinAll keeps everything while the project is open.
        cache.pinAll();
        QCOMPARE(cache.pinnedCount(), 1);
        QCOMPARE(cache.evict(std::chrono::milliseconds(0)), 0);
        QVERIFY(cache.contains(QStringLiteral("b")));
        // clear() drops the entries; holders keep their shared_ptr alive.
        const auto held = cache.find(QStringLiteral("b"));
        cache.clear();
        QCOMPARE(cache.size(), 0);
        QVERIFY(held);
    }

    // ---- render plan (P2) ---------------------------------------------------------

    // A 1-frame-per-value arena: pcm[i*2] = pcm[i*2+1] = values[i].
    static std::shared_ptr<AudioBuffer> makeArena(const QVector<float>& values, int rate = 48000)
    {
        auto buffer = std::make_shared<AudioBuffer>();
        buffer->pcm.resize(values.size() * 2);
        for (int i = 0; i < values.size(); ++i) {
            buffer->pcm[std::size_t(i) * 2] = values[i];
            buffer->pcm[std::size_t(i) * 2 + 1] = values[i];
        }
        buffer->sampleRate = rate;
        buffer->channels = 2;
        buffer->frames = values.size();
        buffer->peaks = PeakPyramid{};
        return buffer;
    }

    // Project with one media item + one track + one clip over `frames` frames.
    static Project planProject(int64_t frames, const QString& path = QStringLiteral("m.wav"))
    {
        Project p;
        MediaItem m;
        m.id = QStringLiteral("m1");
        m.path = path;
        m.sampleRate = 48000;
        m.channels = 2;
        m.frames = frames;
        m.format = QStringLiteral("wav");
        p.mediaPool.append(m);
        Track t;
        t.id = QStringLiteral("t1");
        t.name = QStringLiteral("VOX");
        Clip c;
        c.id = QStringLiteral("c1");
        c.mediaId = m.id;
        c.timelineStart = 0;
        c.sourceOffset = 0;
        c.length = frames;
        t.clips.append(c);
        p.tracks.append(t);
        return p;
    }

    void renderPlanBuilderSchedulesClipsAndKeepsArenas()
    {
        const QVector<float> values{ 0.25f, 0.5f, 0.75f, 1.0f };
        MediaCache cache;
        cache.insert(QStringLiteral("m.wav"), makeArena(values));

        const Project p = planProject(4);
        RenderPlanBuilder builder(&cache);
        const RenderPlan plan = builder.build(p);

        QCOMPARE(plan.sampleRate, 48000);
        QCOMPARE(plan.clips.size(), 1);
        const PlanClip& pc = plan.clips.first();
        QCOMPARE(pc.samples, cache.find(QStringLiteral("m.wav"))->pcm.data());
        QCOMPARE(pc.timelineStart, int64_t(0));
        QCOMPARE(pc.length, int64_t(4));
        QCOMPARE(pc.arenaFrames, int64_t(4));

        // The plan holds the arena: the cache can't evict it while published.
        QCOMPARE(plan.bufferRefs.size(), std::size_t(1));
        QCOMPARE(plan.bufferRefs.front().use_count(), 2); // cache + plan
        QCOMPARE(cache.evict(std::chrono::milliseconds(0)), 0);
    }

    void renderPlanBuilderClampsToMediaBounds()
    {
        // Clip asks for 10 frames from offset 2 of a 4-frame arena: the plan
        // must clamp the window instead of reading past the arena.
        const QVector<float> values{ 0.1f, 0.2f, 0.3f, 0.4f };
        MediaCache cache;
        cache.insert(QStringLiteral("m.wav"), makeArena(values));
        Project p = planProject(10);
        p.tracks.first().clips.first().sourceOffset = 2;
        p.tracks.first().clips.first().length = 10;

        const RenderPlan plan = RenderPlanBuilder(&cache).build(p);
        QCOMPARE(plan.clips.size(), 1);
        QCOMPARE(plan.clips.first().sourceOffset, int64_t(2));
        QCOMPARE(plan.clips.first().length, int64_t(2));
        QCOMPARE(plan.clips.first().samples, cache.find(QStringLiteral("m.wav"))->pcm.data());
    }

    void renderPlanBuilderResolvesMuteSoloAndRate()
    {
        const QVector<float> values{ 0.5f, 0.5f };
        MediaCache cache;
        cache.insert(QStringLiteral("m.wav"), makeArena(values));

        Project p = planProject(2);
        p.tracks.first().clips.first().timelineStart = 0;
        Track second;
        second.id = QStringLiteral("t2");
        second.mute = true;
        Clip c2;
        c2.id = QStringLiteral("c2");
        c2.mediaId = QStringLiteral("m1");
        c2.length = 2;
        c2.timelineStart = 100;
        second.clips.append(c2);
        p.tracks.append(second);

        // Muted track: only the first clip is audible.
        const RenderPlan muted = RenderPlanBuilder(&cache).build(p);
        QCOMPARE(muted.clips.size(), 1);
        QCOMPARE(muted.clips.first().timelineStart, int64_t(0));

        // Solo on the first track silences the (unmuted, but non-solo) second.
        p.tracks.first().solo = true;
        const RenderPlan soloed = RenderPlanBuilder(&cache).build(p);
        QCOMPARE(soloed.anySolo, true);
        QCOMPARE(soloed.clips.size(), 1);
        QCOMPARE(soloed.clips.first().timelineStart, int64_t(0));

        // Clip-level mute is silent too.
        p.tracks.first().solo = false;
        p.tracks.first().clips.first().muted = true;
        p.tracks[1].mute = false;
        const RenderPlan clipMuted = RenderPlanBuilder(&cache).build(p);
        QCOMPARE(clipMuted.clips.size(), 1); // only the second track's clip
        QCOMPARE(clipMuted.clips.first().timelineStart, int64_t(100));

        // An arena at a foreign rate is not playable at the project rate.
        MediaCache odd;
        odd.insert(QStringLiteral("m.wav"), makeArena(values, 44100));
        const RenderPlan wrongRate = RenderPlanBuilder(&odd).build(p);
        QCOMPARE(wrongRate.clips.size(), 0);
    }

    void renderPlanBuilderSkipsMissingMediaFile()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("gone.wav"));
        {
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("RIFF", 4);
        }
        const QVector<float> values{ 0.5f, 0.5f };
        MediaCache cache;
        cache.insert(path, makeArena(values));

        const Project p = planProject(2, path);
        QCOMPARE(RenderPlanBuilder(&cache).build(p).clips.size(), 1);
        QVERIFY(QFile::remove(path));
        QCOMPARE(RenderPlanBuilder(&cache).build(p).clips.size(), 0);
    }

    void streamingRingWritesReadsAndWraps()
    {
        StreamingRing ring(8); // 8 frames: wrap is exercised in 16 frames
        ring.setTotalFrames(16);
        ring.setWant(0);
        const float src[16 * 2] = { 0.0f,0.0f, 1.0f,1.0f, 2.0f,2.0f, 3.0f,3.0f,
                                     4.0f,4.0f, 5.0f,5.0f, 6.0f,6.0f, 7.0f,7.0f,
                                     8.0f,8.0f, 9.0f,9.0f, 10.0f,10.0f, 11.0f,11.0f,
                                     12.0f,12.0f, 13.0f,13.0f, 14.0f,14.0f, 15.0f,15.0f };
        QCOMPARE(ring.writeFrames(src, 8), std::size_t(8));
        ring.setWant(8); // consumer drains the front, producer may wrap
        QCOMPARE(ring.writeFrames(src + 16, 8), std::size_t(8));
        QCOMPARE(ring.writePos(), int64_t(16));
        // After 16 writes the retained window is [8,16): a full 16-frame
        // read gets only the tail, the front is silence (overwritten).
        float out[16 * 2] = {};
        ring.setWant(8);
        QCOMPARE(ring.readFrames(8, out, 8), std::size_t(8));
        for (int i = 0; i < 8; ++i) {
            QCOMPARE(out[i * 2], float(8 + i));
            QCOMPARE(out[i * 2 + 1], float(8 + i));
        }
        QVERIFY(ring.hasFrames(8, 8));
        QVERIFY(!ring.hasFrames(0, 8));
        std::fill_n(out, 32, 7.0f);
        QCOMPARE(ring.readFrames(0, out, 8), std::size_t(0));
        for (int i = 0; i < 16; ++i)
            QCOMPARE(out[i], 0.0f); // underrun frame is silence, not stale
    }

    void streamingRingResetInvalidatesStaleFrames()
    {
        StreamingRing ring(8);
        const float first[8 * 2] = { 1.0f,1.0f, 2.0f,2.0f, 3.0f,3.0f, 4.0f,4.0f,
                                      5.0f,5.0f, 6.0f,6.0f, 7.0f,7.0f, 8.0f,8.0f };
        QCOMPARE(ring.writeFrames(first, 8), std::size_t(8));
        // Seek-like reset: the old [0,8) must not read back as new [0,8).
        ring.resetTo(0);
        float out[8 * 2] = {};
        ring.setWant(0);
        QCOMPARE(ring.readFrames(0, out, 8), std::size_t(0));
        for (float v : out)
            QCOMPARE(v, 0.0f);
        // New data at the same absolute position reads back exactly.
        const float second[8 * 2] = { 0.5f,0.5f, 0.5f,0.5f, 0.5f,0.5f, 0.5f,0.5f,
                                       0.5f,0.5f, 0.5f,0.5f, 0.5f,0.5f, 0.5f,0.5f };
        ring.setWant(0);
        QCOMPARE(ring.writeFrames(second, 8), std::size_t(8));
        QCOMPARE(ring.readFrames(0, out, 8), std::size_t(8));
        for (float v : out)
            QCOMPARE(v, 0.5f);
        // Future frames silence-fill without blocking.
        QCOMPARE(ring.readFrames(8, out, 4), std::size_t(0));
    }

    void streamingRingPacesProducer()
    {
        StreamingRing ring(8);
        ring.setWant(0);
        std::vector<float> src(8 * 2, 1.0f);
        QCOMPARE(ring.freeFrames(), std::size_t(8));
        QCOMPARE(ring.writeFrames(src.data(), 8), std::size_t(8));
        QCOMPARE(ring.freeFrames(), std::size_t(0)); // full: pump must wait
        // Advancing the consumer frees space.
        ring.setWant(4);
        QCOMPARE(ring.freeFrames(), std::size_t(4));
    }

    void streamingCachePinsHoldsAndEvicts()
    {
        StreamingCache cache;
        auto media = std::make_shared<StreamingMedia>();
        media->ring = std::make_shared<StreamingRing>();
        media->sampleRate = 48000;
        media->totalFrames = 48000;
        cache.insert(QStringLiteral("long.wav"), media);
        cache.pin(QStringLiteral("long.wav"));
        // Pinned: never evicts.
        QCOMPARE(cache.evict(std::chrono::milliseconds(0)), 0);
        // Unpinned but still held by the local copy: use_count 2.
        cache.unpin(QStringLiteral("long.wav"));
        QCOMPARE(cache.evict(std::chrono::milliseconds(0)), 0);
        media.reset();
        const auto now = StreamingCache::Clock::now();
        QCOMPARE(cache.evict(std::chrono::milliseconds(100), now + std::chrono::milliseconds(200)), 1);
        QCOMPARE(cache.size(), 0);
        // Peaks for an evicted path are dropped, not resurrected.
        cache.setPeaks(QStringLiteral("long.wav"), PeakPyramid{});
        QVERIFY(!cache.contains(QStringLiteral("long.wav")));
    }

    void renderPlanBuilderSchedulesStreamingRing()
    {
        auto ring = std::make_shared<StreamingRing>(64);
        ring->setTotalFrames(64);
        // DC 0.5 across 64 frames, prefetched in full.
        std::vector<float> pcm(64 * 2, 0.5f);
        ring->setWant(0);
        QCOMPARE(ring->writeFrames(pcm.data(), 64), std::size_t(64));
        auto media = std::make_shared<StreamingMedia>();
        media->ring = ring;
        media->sampleRate = 48000;
        media->totalFrames = 64;
        StreamingCache scache;
        scache.insert(QStringLiteral("long.wav"), media);

        MediaCache empty;
        const Project p = planProject(64, QStringLiteral("long.wav"));
        const RenderPlan plan = RenderPlanBuilder(&empty, &scache).build(p);
        QCOMPARE(plan.clips.size(), 1);
        QCOMPARE(plan.clips.first().samples, static_cast<const float*>(nullptr));
        QCOMPARE(plan.clips.first().stream, ring.get());
        QCOMPARE(plan.clips.first().length, int64_t(64));
        QCOMPARE(plan.streamRefs.size(), std::size_t(1));
        QVERIFY(plan.streamRefs.front() == ring);
        // The plan holds the ring: eviction stays blocked while published.
        scache.unpin(QStringLiteral("long.wav"));
        QCOMPARE(scache.evict(std::chrono::milliseconds(0)), 0);
    }

    void automationValueAtIsGolden()
    {
        // Linear ramp, held flat outside the first/last point.
        const QVector<AutomationPoint> ramp{ AutomationPoint{ 0, 0.0, QStringLiteral("linear") },
                                             AutomationPoint{ 48000, 1.0, QStringLiteral("linear") } };
        QCOMPARE(automationValueAt(ramp, 0.33, -1), 0.0);
        QCOMPARE(automationValueAt(ramp, 0.33, 0), 0.0);
        QCOMPARE(automationValueAt(ramp, 0.33, 24000), 0.5);
        QCOMPARE(automationValueAt(ramp, 0.33, 48000), 1.0);
        QCOMPARE(automationValueAt(ramp, 0.33, 96000), 1.0); // held

        // Step holds the left value until the right point.
        const QVector<AutomationPoint> step{ AutomationPoint{ 0, 0.2, QStringLiteral("step") },
                                             AutomationPoint{ 100, 0.8, QStringLiteral("linear") } };
        QCOMPARE(automationValueAt(step, 0.0, 99), 0.2);
        QCOMPARE(automationValueAt(step, 0.0, 100), 0.8);

        // Exp ramps in the log domain: the midpoint of 0.25 -> 1.0 is 0.5.
        const QVector<AutomationPoint> expLane{ AutomationPoint{ 0, 0.25, QStringLiteral("exp") },
                                               AutomationPoint{ 100, 1.0, QStringLiteral("linear") } };
        QVERIFY(std::abs(automationValueAt(expLane, 0.0, 50) - 0.5) < 1e-12);
        // Exp with a non-positive endpoint falls back to linear.
        const QVector<AutomationPoint> expFallback{ AutomationPoint{ 0, 0.0, QStringLiteral("exp") },
                                                   AutomationPoint{ 100, 1.0, QStringLiteral("linear") } };
        QCOMPARE(automationValueAt(expFallback, 0.0, 50), 0.5);

        // Unknown curves interpolate linearly; an empty lane reads its default.
        const QVector<AutomationPoint> odd{ AutomationPoint{ 0, 0.0, QStringLiteral("bogus") },
                                            AutomationPoint{ 100, 1.0, QStringLiteral("linear") } };
        QCOMPARE(automationValueAt(odd, 0.0, 50), 0.5);
        const QVector<AutomationPoint> empty;
        QCOMPARE(automationValueAt(empty, 0.7, 12345), 0.7);
    }

    void automationStepLandsOnExactSamples()
    {
        // Sample-indexed golden: every point's value lands on its exact
        // sample — including interior step boundaries (ROADMAP P4: "step
        // lands on exact samples").
        const QVector<AutomationPoint> stair{ AutomationPoint{ 0, 0.25, QStringLiteral("step") },
                                              AutomationPoint{ 10, 0.5, QStringLiteral("step") },
                                              AutomationPoint{ 20, 1.0, QStringLiteral("linear") } };
        const struct {
            int64_t t;
            double value;
        } golden[] = {
            { -5, 0.25 },   // held before the first point
            { 0, 0.25 },    // the first value lands exactly at sample 0
            { 9, 0.25 },    // the step holds through sample 9
            { 10, 0.5 },    // the change lands exactly at sample 10
            { 19, 0.5 },
            { 20, 1.0 },    // and this one exactly at sample 20
            { 48000, 1.0 }, // held past the last point
        };
        for (const auto& g : golden)
            QCOMPARE(automationValueAt(stair, -1.0, g.t), g.value);

        // Every curve lands its right endpoint exactly — no a + (b - a)
        // rounding drift at a breakpoint.
        for (const char* curve : { "linear", "exp", "step" }) {
            const QVector<AutomationPoint> seg{
                AutomationPoint{ 0, 0.1, QString::fromLatin1(curve) },
                AutomationPoint{ 100, 0.3, QStringLiteral("linear") }
            };
            QCOMPARE(automationValueAt(seg, 0.0, 0), 0.1);
            QCOMPARE(automationValueAt(seg, 0.0, 100), 0.3);
        }
    }

    void automationTargetsAreDeclared()
    {
        // The DESIGN §5.5 ParamPath vocabulary resolves exactly (P4: the
        // declared FX, A/B and master targets).
        QVERIFY(parseAutomationTarget(QStringLiteral("track.gain")).kind
                == AutomationTargetKind::TrackGain);
        QVERIFY(parseAutomationTarget(QStringLiteral("track.pan")).kind
                == AutomationTargetKind::TrackPan);
        QVERIFY(parseAutomationTarget(QStringLiteral("track.mute")).kind
                == AutomationTargetKind::TrackMute);
        QVERIFY(parseAutomationTarget(QStringLiteral("ab.fader")).kind
                == AutomationTargetKind::AbFader);
        QVERIFY(parseAutomationTarget(QStringLiteral("master.gain")).kind
                == AutomationTargetKind::MasterGain);
        const AutomationTarget fx =
            parseAutomationTarget(QStringLiteral("fx.vox.thresholdDb"));
        QVERIFY(fx.kind == AutomationTargetKind::Fx);
        QCOMPARE(fx.entityId, QStringLiteral("vox"));
        QCOMPARE(fx.param, QStringLiteral("thresholdDb"));

        // Unknown or malformed paths are preserved in the model but flagged.
        for (const char* path : { "", "track.volume", "master.volume", "fx.vox", "fx..gain",
                                  "fx.vox.", "fx.a.b.c" }) {
            const AutomationTarget t = parseAutomationTarget(QString::fromLatin1(path));
            QVERIFY2(!t.known(), path);
        }

        // Declared automatable FX parameters (v1): the gain-law parameters
        // the DSP consumes exactly per sample.
        FxParam param = FxParam::None;
        QVERIFY(resolveFxParam(QStringLiteral("gain"), QStringLiteral("gain"), param));
        QVERIFY(param == FxParam::Gain);
        QVERIFY(resolveFxParam(QStringLiteral("comp"), QStringLiteral("thresholdDb"), param));
        QVERIFY(param == FxParam::CompThreshold);
        QVERIFY(resolveFxParam(QStringLiteral("comp"), QStringLiteral("ratio"), param));
        QVERIFY(param == FxParam::CompRatio);
        QVERIFY(resolveFxParam(QStringLiteral("comp"), QStringLiteral("attackMs"), param));
        QVERIFY(param == FxParam::CompAttack);
        QVERIFY(resolveFxParam(QStringLiteral("comp"), QStringLiteral("releaseMs"), param));
        QVERIFY(param == FxParam::CompRelease);
        QVERIFY(resolveFxParam(QStringLiteral("comp"), QStringLiteral("makeupDb"), param));
        QVERIFY(param == FxParam::CompMakeup);
        QVERIFY(resolveFxParam(QStringLiteral("limiter"), QStringLiteral("ceilingDb"), param));
        QVERIFY(param == FxParam::LimCeiling);
        QVERIFY(resolveFxParam(QStringLiteral("limiter"), QStringLiteral("releaseMs"), param));
        QVERIFY(param == FxParam::LimRelease);

        // eq3 coefficients are structural (Fx.h); the knee is derived and
        // never a lane target.
        QVERIFY(!resolveFxParam(QStringLiteral("eq3"), QStringLiteral("lowGainDb"), param));
        QVERIFY(!resolveFxParam(QStringLiteral("eq3"), QStringLiteral("midFreq"), param));
        QVERIFY(!resolveFxParam(QStringLiteral("gain"), QStringLiteral("thresholdDb"), param));
        QVERIFY(!resolveFxParam(QStringLiteral("comp"), QStringLiteral("ceilingDb"), param));
        QVERIFY(!resolveFxParam(QStringLiteral("bogus"), QStringLiteral("gain"), param));
    }

    void automationTargetValuesAreGolden()
    {
        // Sample-indexed golden values per declared target: the shared
        // evaluator plus the target's domain clamp — exactly what UI
        // preview, the live mix and the bounce read.

        // master.gain / track.gain — log-domain exp ramp (positive endpoints),
        // clamped to the project gain range.
        const QVector<AutomationPoint> expRamp{ AutomationPoint{ 0, 0.25, QStringLiteral("exp") },
                                                AutomationPoint{ 100, 1.0, QStringLiteral("linear") } };
        QCOMPARE(clampAutomationValue(AutomationTargetKind::MasterGain, FxParam::None,
                                      automationValueAt(expRamp, 1.0, 0)),
                 0.25);
        QVERIFY(std::abs(clampAutomationValue(AutomationTargetKind::MasterGain, FxParam::None,
                                              automationValueAt(expRamp, 1.0, 50))
                         - 0.5)
                < 1e-12); // log-domain midpoint of 0.25 -> 1.0
        QCOMPARE(clampAutomationValue(AutomationTargetKind::MasterGain, FxParam::None,
                                      automationValueAt(expRamp, 1.0, 100)),
                 1.0);
        QCOMPARE(clampAutomationValue(AutomationTargetKind::MasterGain, FxParam::None, -3.0), 0.0);
        QCOMPARE(clampAutomationValue(AutomationTargetKind::MasterGain, FxParam::None, 12.0), 4.0);
        QCOMPARE(clampAutomationValue(AutomationTargetKind::TrackGain, FxParam::None, 0.5), 0.5);
        QCOMPARE(clampAutomationValue(AutomationTargetKind::TrackGain, FxParam::None, -1.0), 0.0);

        // track.pan — [-1, 1].
        QCOMPARE(clampAutomationValue(AutomationTargetKind::TrackPan, FxParam::None, -2.0), -1.0);
        QCOMPARE(clampAutomationValue(AutomationTargetKind::TrackPan, FxParam::None, 0.25), 0.25);

        // track.mute — gate at >= 0.5; the step lands on its exact sample.
        const QVector<AutomationPoint> gate{ AutomationPoint{ 0, 0.0, QStringLiteral("step") },
                                             AutomationPoint{ 64, 1.0, QStringLiteral("step") } };
        QVERIFY(!automationMutedAt(gate, 63));
        QVERIFY(automationMutedAt(gate, 64));
        QVERIFY(!automationMutedAt(QVector<AutomationPoint>{}, 0)); // empty: audible

        // ab.fader — [0, 1].
        QCOMPARE(clampAutomationValue(AutomationTargetKind::AbFader, FxParam::None, -0.5), 0.0);
        QCOMPARE(clampAutomationValue(AutomationTargetKind::AbFader, FxParam::None, 0.5), 0.5);
        QCOMPARE(clampAutomationValue(AutomationTargetKind::AbFader, FxParam::None, 1.5), 1.0);

        // FX params clamp into the same ranges makeFxSpec validates.
        QCOMPARE(clampAutomationValue(AutomationTargetKind::Fx, FxParam::Gain, 2.5), 2.5);
        QCOMPARE(clampAutomationValue(AutomationTargetKind::Fx, FxParam::Gain, 40.0), 16.0);
        QCOMPARE(clampAutomationValue(AutomationTargetKind::Fx, FxParam::CompThreshold, 5.0), 0.0);
        QCOMPARE(clampAutomationValue(AutomationTargetKind::Fx, FxParam::CompThreshold, -200.0),
                 -120.0);
        QCOMPARE(clampAutomationValue(AutomationTargetKind::Fx, FxParam::CompRatio, 4.0), 4.0);
        QCOMPARE(clampAutomationValue(AutomationTargetKind::Fx, FxParam::CompRatio, 0.5), 1.0);
        QCOMPARE(clampAutomationValue(AutomationTargetKind::Fx, FxParam::CompAttack, 0.0), 1e-3);
        QCOMPARE(clampAutomationValue(AutomationTargetKind::Fx, FxParam::LimCeiling, -0.3), -0.3);
        QCOMPARE(clampAutomationValue(AutomationTargetKind::Fx, FxParam::CompMakeup, 6.0), 6.0);

        // The DSP conversion table and makeFxSpec agree bit for bit — an
        // automated value and the equal static param are one math (Fx.h).
        FxInstance comp;
        comp.id = QStringLiteral("c");
        comp.type = QStringLiteral("comp");
        comp.params = QJsonObject{ { QStringLiteral("thresholdDb"), -20.0 },
                                   { QStringLiteral("ratio"), 4.0 },
                                   { QStringLiteral("attackMs"), 1.0 },
                                   { QStringLiteral("releaseMs"), 100.0 },
                                   { QStringLiteral("makeupDb"), 6.0 } };
        FxSpec spec;
        QVERIFY(makeFxSpec(comp, 48000, spec));
        QCOMPARE(spec.compThreshold, fxParamDspValue(FxParam::CompThreshold, -20.0, 48000.0));
        QCOMPARE(spec.compSlope, fxParamDspValue(FxParam::CompRatio, 4.0, 48000.0));
        QCOMPARE(spec.compAtkCoef, fxParamDspValue(FxParam::CompAttack, 1.0, 48000.0));
        QCOMPARE(spec.compRelCoef, fxParamDspValue(FxParam::CompRelease, 100.0, 48000.0));
        QCOMPARE(spec.compMakeup, fxParamDspValue(FxParam::CompMakeup, 6.0, 48000.0));
        QCOMPARE(spec.compThreshold, 0.1f);  // -20 dBFS
        QCOMPARE(spec.compSlope, -0.75f);    // ratio 4

        FxInstance limiter;
        limiter.id = QStringLiteral("l");
        limiter.type = QStringLiteral("limiter");
        limiter.params = QJsonObject{ { QStringLiteral("ceilingDb"), -0.3 } };
        QVERIFY(makeFxSpec(limiter, 48000, spec));
        QCOMPARE(spec.limCeiling, fxParamDspValue(FxParam::LimCeiling, -0.3, 48000.0));
        QCOMPARE(spec.limKnee, fxParamDspValue(FxParam::LimKnee, -0.3, 48000.0));

        FxInstance gain;
        gain.id = QStringLiteral("g");
        gain.type = QStringLiteral("gain");
        gain.params = QJsonObject{ { QStringLiteral("gain"), 2.5 } };
        QVERIFY(makeFxSpec(gain, 48000, spec));
        QCOMPARE(spec.gain, fxParamDspValue(FxParam::Gain, 2.5, 48000.0));
        QCOMPARE(spec.gain, 2.5f);
    }

    void renderPlanBuilderBakesTrackGainAndAutomation()
    {
        const QVector<float> values{ 0.5f, 0.5f };
        MediaCache cache;
        cache.insert(QStringLiteral("m.wav"), makeArena(values));

        Project p = planProject(2);
        p.tracks.first().gain = 0.4;
        p.tracks.first().pan = -0.3;
        AutomationLane gainLane;
        gainLane.id = QStringLiteral("g");
        gainLane.target = QStringLiteral("track.gain");
        gainLane.defaultValue = 1.0;
        gainLane.points.append(AutomationPoint{ 100, 0.9, QStringLiteral("linear") });
        gainLane.points.append(AutomationPoint{ 0, 0.1, QStringLiteral("linear") }); // unsorted on purpose
        p.tracks.first().automation.append(gainLane);
        AutomationLane emptyPanLane;
        emptyPanLane.id = QStringLiteral("p");
        emptyPanLane.target = QStringLiteral("track.pan");
        emptyPanLane.defaultValue = 0.2;
        p.tracks.first().automation.append(emptyPanLane); // empty: bakes as no automation

        const RenderPlan plan = RenderPlanBuilder(&cache).build(p);
        QCOMPARE(plan.clips.size(), 1);
        const PlanClip& pc = plan.clips.first();
        QCOMPARE(pc.trackGain, 0.4f);
        QCOMPARE(pc.pan, -0.3f);
        QCOMPARE(pc.gainAutomation.size(), 2);
        QVERIFY(pc.gainAutomation[0].t < pc.gainAutomation[1].t); // the builder sorts
        QCOMPARE(pc.gainAutomation[0].value, 0.1);
        QCOMPARE(pc.gainAutomation[1].value, 0.9);
        QVERIFY(pc.panAutomation.isEmpty());
    }

    void renderPlanBuilderResolvesAutomationTargets()
    {
        // The declared global targets (DESIGN §5.5): ab.fader, master.gain and
        // fx.<id>.<param> resolve into the plan; track.mute bakes per clip;
        // unknown targets and unresolvable fx paths are preserved but never
        // resolved (ROADMAP P4 automation).
        const QVector<float> values{ 0.5f, 0.5f };
        MediaCache cache;
        cache.insert(QStringLiteral("m.wav"), makeArena(values));

        Project p = planProject(2);
        FxInstance gain;
        gain.id = QStringLiteral("gf");
        gain.type = QStringLiteral("gain");
        p.tracks.first().fxChain.append(gain);
        FxInstance comp;
        comp.id = QStringLiteral("cf");
        comp.type = QStringLiteral("comp");
        comp.enabled = false; // disabled: never in the audio path
        p.tracks.first().fxChain.append(comp);
        FxInstance busGain = gain;
        busGain.id = QStringLiteral("bg");
        p.ab.busB.fxChain.append(busGain);

        const auto lane = [](const QString& id, const QString& target, double v) {
            AutomationLane l;
            l.id = id;
            l.target = target;
            l.points.append(AutomationPoint{ 0, v, QStringLiteral("linear") });
            return l;
        };
        p.tracks.first().automation.append(lane(QStringLiteral("m"), QStringLiteral("track.mute"), 0.0));
        p.tracks.first().automation.append(lane(QStringLiteral("f"), QStringLiteral("ab.fader"), 0.25));
        p.tracks.first().automation.append(lane(QStringLiteral("g"), QStringLiteral("master.gain"), 0.5));
        p.tracks.first().automation.append(lane(QStringLiteral("x"), QStringLiteral("fx.gf.gain"), 2.0));
        p.tracks.first().automation.append(
            lane(QStringLiteral("xb"), QStringLiteral("fx.bg.gain"), 3.0));
        // Unresolvable or undeclared: a disabled insert, an absent fx id, an
        // undeclared param, and an unknown ParamPath.
        p.tracks.first().automation.append(
            lane(QStringLiteral("y"), QStringLiteral("fx.cf.thresholdDb"), -30.0));
        p.tracks.first().automation.append(lane(QStringLiteral("z"), QStringLiteral("fx.nope.gain"), 1.0));
        p.tracks.first().automation.append(lane(QStringLiteral("q"), QStringLiteral("fx.gf.eq"), 1.0));
        p.tracks.first().automation.append(
            lane(QStringLiteral("u"), QStringLiteral("track.volume"), 1.0));
        // First lane per destination wins: this duplicate is not resolved.
        Track second;
        second.id = QStringLiteral("t2");
        second.automation.append(lane(QStringLiteral("g2"), QStringLiteral("master.gain"), 0.125));
        p.tracks.append(second);

        const RenderPlan plan = RenderPlanBuilder(&cache).build(p);
        QCOMPARE(plan.clips.size(), 1);
        const PlanClip& pc = plan.clips.first();
        QCOMPARE(pc.muteAutomation.size(), 1); // track.mute bakes per clip
        QCOMPARE(pc.muteAutomation.first().value, 0.0);

        QCOMPARE(plan.mix.abFaderLane.size(), 1);
        QCOMPARE(plan.mix.abFaderLane.first().value, 0.25);
        QCOMPARE(plan.mix.master.gainLane.size(), 1);
        QCOMPARE(plan.mix.master.gainLane.first().value, 0.5); // first wins

        // fx.<id>.<param> resolves against the chain that owns the insert.
        QCOMPARE(plan.mix.tracks[0].fxLanes.size(), std::size_t(1));
        const PlanFxLane& trackLane = plan.mix.tracks[0].fxLanes.front();
        QCOMPARE(int(trackLane.fx), 0); // the first (only) plan insert
        QVERIFY(trackLane.param == FxParam::Gain);
        QCOMPARE(trackLane.points.size(), 1);
        QCOMPARE(trackLane.points.first().value, 2.0);
        QCOMPARE(plan.mix.busB.fxLanes.size(), std::size_t(1));
        QVERIFY(plan.mix.busB.fxLanes.front().param == FxParam::Gain);
        QCOMPARE(plan.mix.busB.fxLanes.front().points.first().value, 3.0);
        QVERIFY(plan.mix.busA.fxLanes.empty());
        QVERIFY(plan.mix.master.fxLanes.empty()); // the built-in limiter has no fx id
        QVERIFY(plan.mix.valid);
    }

    void renderPlanBuilderSortsClipsAndDedupesArenas()
    {
        const QVector<float> values{ 0.5f, 0.5f };
        MediaCache cache;
        cache.insert(QStringLiteral("m.wav"), makeArena(values));

        Project p = planProject(2);
        p.tracks.first().clips.first().timelineStart = 500;
        Clip second = p.tracks.first().clips.first();
        second.id = QStringLiteral("c2");
        second.timelineStart = 100;
        p.tracks.first().clips.append(second);

        const RenderPlan plan = RenderPlanBuilder(&cache).build(p);
        QCOMPARE(plan.clips.size(), 2);
        QVERIFY(plan.clips[0].timelineStart < plan.clips[1].timelineStart);
        // Both clips share one arena: the plan must hold exactly one reference.
        QCOMPARE(plan.bufferRefs.size(), std::size_t(1));
    }

    // ---- P4 slice 1: FX inserts + mix graph ------------------------------------------

    void fxSpecBuildsDefaultsAndRejectsInvalidCoefficients()
    {
        FxSpec spec;

        // An empty params object builds with documented defaults — the DESIGN
        // §5 example insert is exactly this shape.
        FxInstance gain;
        gain.id = QStringLiteral("g");
        gain.type = QStringLiteral("gain");
        QVERIFY(makeFxSpec(gain, 48000, spec));
        QVERIFY(spec.kind == FxSpec::Kind::Gain);
        QCOMPARE(spec.gain, 1.0f);

        FxInstance comp;
        comp.type = QStringLiteral("comp");
        QVERIFY(makeFxSpec(comp, 48000, spec));
        QVERIFY(spec.kind == FxSpec::Kind::Comp);

        FxInstance eq;
        eq.type = QStringLiteral("eq3");
        QVERIFY(makeFxSpec(eq, 48000, spec));
        QVERIFY(spec.kind == FxSpec::Kind::Eq3);

        FxInstance lim;
        lim.type = QStringLiteral("limiter");
        QVERIFY(makeFxSpec(lim, 48000, spec));
        QVERIFY(spec.kind == FxSpec::Kind::Limiter);

        // A disabled insert is not in the audio path: it builds as None.
        FxInstance off;
        off.type = QStringLiteral("reverb");
        off.enabled = false;
        QVERIFY(makeFxSpec(off, 48000, spec));
        QVERIFY(spec.kind == FxSpec::Kind::None);

        // Unknown enabled type, non-numeric params, out-of-range params and a
        // bad sample rate are all unbuildable — never a silent default.
        FxInstance unknown;
        unknown.type = QStringLiteral("reverb");
        QVERIFY(!makeFxSpec(unknown, 48000, spec));
        QVERIFY(!makeFxSpec(gain, 0, spec));

        FxInstance badRatio;
        badRatio.type = QStringLiteral("comp");
        badRatio.params = QJsonObject{ { QStringLiteral("ratio"), 0.5 } };
        QVERIFY(!makeFxSpec(badRatio, 48000, spec));

        FxInstance textGain;
        textGain.type = QStringLiteral("gain");
        textGain.params = QJsonObject{ { QStringLiteral("gain"), QStringLiteral("loud") } };
        QVERIFY(!makeFxSpec(textGain, 48000, spec));

        FxInstance nanGain;
        nanGain.type = QStringLiteral("gain");
        nanGain.params = QJsonObject{ { QStringLiteral("gain"),
                                        std::numeric_limits<double>::quiet_NaN() } };
        QVERIFY(!makeFxSpec(nanGain, 48000, spec));

        FxInstance badFreq;
        badFreq.type = QStringLiteral("eq3");
        badFreq.params = QJsonObject{ { QStringLiteral("lowFreq"), 30000.0 } }; // >= nyquist
        QVERIFY(!makeFxSpec(badFreq, 48000, spec));

        FxInstance badCeiling;
        badCeiling.type = QStringLiteral("limiter");
        badCeiling.params = QJsonObject{ { QStringLiteral("ceilingDb"), 3.0 } }; // > 0 dBFS
        QVERIFY(!makeFxSpec(badCeiling, 48000, spec));

        // A rejected build never partially mutates the caller's spec.
        FxSpec frozen;
        frozen.kind = FxSpec::Kind::Gain;
        frozen.gain = 0.25f;
        QVERIFY(!makeFxSpec(badRatio, 48000, frozen));
        QCOMPARE(frozen.gain, 0.25f);
        QVERIFY(frozen.kind == FxSpec::Kind::Gain);
    }

    void fxGainEqCompLimiterProcessDspMath()
    {
        // Gain scales both channels.
        FxSpec gain;
        gain.kind = FxSpec::Kind::Gain;
        gain.gain = 0.5f;
        FxState st;
        float gbuf[4] = { 1.0f, -2.0f, 0.5f, 0.25f };
        processFx(gain, st, gbuf, 2);
        QCOMPARE(gbuf[0], 0.5f);
        QCOMPARE(gbuf[1], -1.0f);
        QCOMPARE(gbuf[2], 0.25f);
        QCOMPARE(gbuf[3], 0.125f);

        // EQ3 at 0 dB on every band is the identity (RBJ shelves/peak
        // normalize to b == a at unity gain).
        FxInstance eqFx;
        eqFx.type = QStringLiteral("eq3");
        FxSpec eq;
        QVERIFY(makeFxSpec(eqFx, 48000, eq));
        std::vector<float> tone(256 * 2), copy;
        for (std::size_t i = 0; i < 256; ++i) {
            const float v = float(std::sin(2.0 * M_PI * 1000.0 * double(i) / 48000.0));
            tone[i * 2] = v;
            tone[i * 2 + 1] = v;
        }
        copy = tone;
        FxState eqState;
        processFx(eq, eqState, tone.data(), 256);
        // Bit-exact: a 0 dB band is an identity insert and is skipped rather
        // than rounded through the recurrence.
        for (std::size_t i = 0; i < tone.size(); ++i)
            QCOMPARE(tone[i], copy[i]);

        // Compressor (zero-lookahead): DC 1.0 settles at
        // thr·(level/thr)^(1/ratio) — sample-indexed and reproducible.
        FxInstance compFx;
        compFx.type = QStringLiteral("comp");
        compFx.params = QJsonObject{ { QStringLiteral("thresholdDb"), -6.0 },
                                     { QStringLiteral("ratio"), 4.0 },
                                     { QStringLiteral("attackMs"), 1.0 },
                                     { QStringLiteral("releaseMs"), 50.0 } };
        FxSpec comp;
        QVERIFY(makeFxSpec(compFx, 48000, comp));
        std::vector<float> dc(48000 * 2, 1.0f);
        FxState compState;
        processFx(comp, compState, dc.data(), 48000);
        const double thr = std::pow(10.0, -6.0 / 20.0);
        const double compExpected = thr * std::pow(1.0 / thr, 1.0 / 4.0);
        QVERIFY(std::fabs(dc[47999 * 2] - compExpected) < 1e-3);
        QVERIFY(std::fabs(dc[47999 * 2 + 1] - compExpected) < 1e-3);

        // Master soft limiter: hot DC settles exactly at the ceiling;
        // content below the knee passes bit-exact (golden renders stay put).
        FxInstance limFx;
        limFx.type = QStringLiteral("limiter");
        FxSpec lim;
        QVERIFY(makeFxSpec(limFx, 48000, lim));
        std::vector<float> hot(48000 * 2, 1.0f);
        FxState limState;
        processFx(lim, limState, hot.data(), 48000);
        const double ceiling = std::pow(10.0, -0.3 / 20.0);
        QVERIFY(std::fabs(hot[47999 * 2] - ceiling) < 1e-3);
        QVERIFY(std::fabs(hot[47999 * 2 + 1] - ceiling) < 1e-3);
        std::vector<float> quiet(256 * 2, 0.25f);
        FxState quietState;
        processFx(lim, quietState, quiet.data(), 256);
        QCOMPARE(quiet[0], 0.25f);
        QCOMPARE(quiet[255 * 2], 0.25f);
    }

    void abGainCurvesHoldConstantPower()
    {
        // Endpoints snap exactly so A-only/B-only are bit-precise.
        float gA = 0.0f, gB = 0.0f;
        abCrossfadeGains(0.0f, gA, gB);
        QCOMPARE(gA, 1.0f);
        QCOMPARE(gB, 0.0f);
        abCrossfadeGains(1.0f, gA, gB);
        QCOMPARE(gA, 0.0f);
        QCOMPARE(gB, 1.0f);
        // Equal power everywhere between: gA² + gB² == 1.
        for (int i = 0; i <= 1000; ++i) {
            abCrossfadeGains(float(i) / 1000.0f, gA, gB);
            QVERIFY(std::fabs(gA * gA + gB * gB - 1.0f) < 1e-5f);
        }

        // Split balance: full level in each ear at center (DESIGN §4.5).
        float gL = 0.0f, gR = 0.0f;
        abSplitGains(0.0f, gL, gR);
        QCOMPARE(gL, 1.0f);
        QCOMPARE(gR, 0.0f);
        abSplitGains(0.5f, gL, gR);
        QCOMPARE(gL, 1.0f);
        QCOMPARE(gR, 1.0f);
        abSplitGains(1.0f, gL, gR);
        QCOMPARE(gL, 0.0f);
        QCOMPARE(gR, 1.0f);
    }

    void builderEmitsMixGraphAndRejectsInvalidChains()
    {
        const QVector<float> values{ 0.5f, 0.5f };
        MediaCache cache;
        cache.insert(QStringLiteral("m.wav"), makeArena(values));

        Project p = planProject(2);
        Track& t1 = p.tracks.first();
        t1.abRouting = QStringLiteral("B");
        FxInstance trackFx;
        trackFx.id = QStringLiteral("fx1");
        trackFx.type = QStringLiteral("gain");
        trackFx.params = QJsonObject{ { QStringLiteral("gain"), 0.5 } };
        t1.fxChain.append(trackFx);

        Track t2 = t1;
        t2.id = QStringLiteral("t2");
        t2.abRouting = QStringLiteral("A");
        t2.fxChain.clear();
        t2.clips.clear();
        Clip c2 = t1.clips.first();
        c2.id = QStringLiteral("c2");
        t2.clips.append(c2);
        p.tracks.append(t2);

        p.ab.busB.gain = 0.75;
        FxInstance busFx;
        busFx.id = QStringLiteral("eqB");
        busFx.type = QStringLiteral("eq3");
        p.ab.busB.fxChain.append(busFx);
        p.master.gain = 0.9;

        bool ok = false;
        const RenderPlan plan = RenderPlanBuilder(&cache).build(p, &ok);
        QVERIFY(ok);
        QVERIFY(plan.mix.valid);
        QVERIFY(plan.mix.structured);

        // Per-track buses: routing, FX coefficients, and clip binding.
        QCOMPARE(plan.mix.tracks.size(), 2);
        QCOMPARE(plan.mix.tracks[0].abRoute, uint8_t(1)); // "B"
        QCOMPARE(plan.mix.tracks[1].abRoute, uint8_t(0)); // "A"
        QCOMPARE(plan.mix.tracks[0].fx.size(), std::size_t(1));
        QVERIFY(plan.mix.tracks[0].fx[0].kind == FxSpec::Kind::Gain);
        QCOMPARE(plan.mix.tracks[0].fx[0].gain, 0.5f);
        QCOMPARE(plan.mix.tracks[0].gain, 1.0f); // track gain stays baked per clip
        QCOMPARE(plan.clips.size(), 2);
        QCOMPARE(plan.clips[0].trackBus, 0);
        QCOMPARE(plan.clips[1].trackBus, 1);

        // Bus chains + master chain (gain + soft limiter).
        QCOMPARE(plan.mix.busB.gain, 0.75f);
        QCOMPARE(plan.mix.busB.fx.size(), std::size_t(1));
        QCOMPARE(plan.mix.busA.fx.size(), std::size_t(0));
        QCOMPARE(plan.mix.master.gain, 0.9f);
        QCOMPARE(plan.mix.master.fx.size(), std::size_t(1));
        QVERIFY(plan.mix.master.fx[0].kind == FxSpec::Kind::Limiter);

        // One invalid insert rejects the whole plan — never a partial chain.
        Project bad = p;
        FxInstance broken;
        broken.id = QStringLiteral("bad");
        broken.type = QStringLiteral("comp");
        broken.params = QJsonObject{ { QStringLiteral("ratio"), 0.5 } };
        bad.tracks.first().fxChain.append(broken);
        bool ok2 = true;
        const RenderPlan rejected = RenderPlanBuilder(&cache).build(bad, &ok2);
        QVERIFY(!ok2);
        QVERIFY(!rejected.mix.valid);
    }

    void clipEndSaturatesInsteadOfOverflowing()
    {
        Clip c;
        c.timelineStart = std::numeric_limits<int64_t>::max() - 4;
        c.length = 10;
        QCOMPARE(c.end(), std::numeric_limits<int64_t>::max());

        c.timelineStart = 100;
        c.length = 25;
        QCOMPARE(c.end(), int64_t(125));
    }

    void streamingRingRejectsOutOfRangeReads()
    {
        StreamingRing ring(1024);
        const float frame[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
        QCOMPARE(ring.writeFrames(frame, 2), std::size_t(2));

        std::vector<float> out(8 * 2, 42.0f);
        QCOMPARE(ring.readFrames(std::numeric_limits<int64_t>::max() - 3, out.data(), 8),
                 std::size_t(0));
        for (const float v : out)
            QCOMPARE(v, 0.0f);
        QVERIFY(!ring.hasFrames(std::numeric_limits<int64_t>::max() - 3, 8));

        // Negative positions are silence, never a wrapped ring index.
        QCOMPARE(ring.readFrames(-5, out.data(), 8), std::size_t(0));
    }
};

QTEST_GUILESS_MAIN(TestCore)
#include "tst_core.moc"