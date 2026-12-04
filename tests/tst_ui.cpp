// tst_ui — offscreen gate for the shell (DESIGN.md §13): theme, contrast,
// A/B fader, timeline math, the smoke journey, shortcut guard.
#include "core/media/MediaCache.h"
#include "core/media/MediaProbe.h"
#include "core/persistence/Settings.h"
#include "ui/mixer/AbFader.h"
#include "ui/mixer/MixerPanel.h"
#include "ui/shell/DeviceRecovery.h"
#include "ui/shell/MainWindow.h"
#include "ui/shell/Smoke.h"
#include "ui/shell/Transport.h"
#include "ui/theme/Icons.h"
#include "ui/theme/ThemeManager.h"
#include "ui/timeline/TimelineWidget.h"

#include <QApplication>
#include <QContextMenuEvent>
#include <QFile>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMenu>
#include <QMouseEvent>
#include <QPalette>
#include <QPointingDevice>
#include <QScrollBar>
#include <QStandardPaths>
#include <QStyle>
#include <QTemporaryDir>
#include <QUndoCommand>
#include <QUndoStack>
#include <QStatusBar>
#include <QToolButton>
#include <QLabel>
#include <QtTest>

#include <cmath>
#include <vector>

#include "core/commands/Commands.h"

using namespace ses::ui;

namespace {

// Synthetic mouse events go through the viewport (QAbstractScrollArea
// filters viewport events and dispatches them to the subclass handlers).
void sendMouse(TimelineWidget* tl, QEvent::Type type, const QPoint& p, Qt::MouseButton b,
               Qt::MouseButtons bs, Qt::KeyboardModifiers mods = Qt::NoModifier)
{
    QMouseEvent ev(type, QPointF(p), tl->viewport()->mapToGlobal(p), b, bs, mods,
                   QPointingDevice::primaryPointingDevice());
    QApplication::sendEvent(tl->viewport(), &ev);
}

class FakeEngine final : public ses::engine::Engine {
public:
    bool available() const override { return online; }
    void play() override { st.playing = true; }
    void stop() override { st.playing = false; }
    void seek(int64_t sample) override { st.playhead = sample; }
    void setLoop(bool on, int64_t start, int64_t end) override
    {
        st.loop = on;
        st.loopStart = start;
        st.loopEnd = end;
    }
    void setAbFader(double x) override { abFader = x; }
    void setAbMode(bool split) override { abSplit = split; }
    ses::engine::TransportState state() const override
    {
        return online ? st : ses::engine::TransportState{};
    }
    bool nextTelemetry(ses::engine::Telemetry& out) override
    {
        if (telemetryQueue.empty())
            return false;
        out = telemetryQueue.front();
        telemetryQueue.erase(telemetryQueue.begin());
        return true;
    }
    bool nextDeviceEvent(ses::engine::DeviceEvent&) override { return false; }
    void publishPlan(ses::core::RenderPlan* plan) override
    {
        if (plan) {
            ++publishedPlans;
            publishedValid = plan->mix.valid;
        }
        delete plan;
    }
    void reclaimPlans() override {}

    bool online = true;
    double abFader = 0.5;
    bool abSplit = false;
    std::vector<ses::engine::Telemetry> telemetryQueue; // drained by Transport
    int publishedPlans = 0;
    bool publishedValid = true;
    ses::engine::TransportState st;
};

} // namespace

class TestUi : public QObject {
    Q_OBJECT
private slots:
    void initTestCase()
    {
        Q_INIT_RESOURCE(assets);
        QStandardPaths::setTestModeEnabled(true);
    }

    void themeToggleRestyles()
    {
        MainWindow w;
        ThemeManager* tm = ThemeManager::instance();
        w.applyThemeMode(QStringLiteral("dark"));
        const QString darkBg = tm->color(QStringLiteral("bg")).name();
        QVERIFY(qApp->styleSheet().contains(QStringLiteral("palette(window)")));
        QVERIFY(qApp->styleSheet().contains(QStringLiteral("palette(mid)")));
        QCOMPARE(qApp->palette().color(QPalette::Window).name(), darkBg);
        QCOMPARE(w.palette().color(QPalette::Window).name(), darkBg);
        QVERIFY(tm->isDark());
        auto iconPixel = [] {
            const QImage image = sesIcon(QStringLiteral("play")).pixmap(24, 24).toImage();
            QColor result;
            int maxAlpha = 0;
            for (int y = 0; y < image.height(); ++y) {
                for (int x = 0; x < image.width(); ++x) {
                    const QColor pixel = image.pixelColor(x, y);
                    if (pixel.alpha() > maxAlpha) {
                        maxAlpha = pixel.alpha();
                        result = pixel;
                    }
                }
            }
            return result;
        };
        QCOMPARE(iconPixel().rgb(), tm->color(QStringLiteral("text")).rgb());

        w.applyThemeMode(QStringLiteral("light"));
        const QString lightBg = tm->color(QStringLiteral("bg")).name();
        QVERIFY(qApp->styleSheet().contains(QStringLiteral("palette(window)")));
        QVERIFY(qApp->styleSheet().contains(QStringLiteral("palette(mid)")));
        QCOMPARE(qApp->palette().color(QPalette::Window).name(), lightBg);
        QCOMPARE(w.palette().color(QPalette::Window).name(), lightBg);
        QVERIFY(!tm->isDark());
        QCOMPARE(iconPixel().rgb(), tm->color(QStringLiteral("text")).rgb());
        QCOMPARE(ses::core::Settings::load().theme, QStringLiteral("light"));

        // Secondary text uses the contrast-checked role, never Mid.
        QCOMPARE(qApp->palette().color(QPalette::PlaceholderText).name(),
                 tm->color(QStringLiteral("textSecondary")).name());
    }

    void tokenSchema()
    {
        // Both themes must define exactly the same token keys; every @token
        // referenced by the QSS template must resolve in both (no magenta
        // fallback, no per-theme schema drift).
        QFile darkFile(QStringLiteral(":/theme/tokens.dark.json"));
        QVERIFY(darkFile.open(QIODevice::ReadOnly));
        const QStringList darkKeys = QJsonDocument::fromJson(darkFile.readAll()).object().keys();
        QFile lightFile(QStringLiteral(":/theme/tokens.light.json"));
        QVERIFY(lightFile.open(QIODevice::ReadOnly));
        const QStringList lightKeys = QJsonDocument::fromJson(lightFile.readAll()).object().keys();
        QStringList d = darkKeys, l = lightKeys;
        d.sort(); l.sort();
        QCOMPARE(d, l);

        QFile tf(QStringLiteral(":/theme/app.qss.template"));
        QVERIFY(tf.open(QIODevice::ReadOnly));
        const QString qss = QString::fromUtf8(tf.readAll());
        static const QRegularExpression re(QStringLiteral("@([A-Za-z0-9_]+)"));
        QSet<QString> referenced;
        auto it = re.globalMatch(qss);
        while (it.hasNext())
            referenced.insert(it.next().captured(1));
        QVERIFY(!referenced.isEmpty());
        for (const QString& key : referenced) {
            QVERIFY2(darkKeys.contains(key), qPrintable("dark missing " + key));
            QVERIFY2(lightKeys.contains(key), qPrintable("light missing " + key));
        }
    }

    void tokenContrast()
    {
        ThemeManager* tm = ThemeManager::instance();
        for (const QString& mode : { QStringLiteral("dark"), QStringLiteral("light") }) {
            tm->setMode(ThemeManager::modeFromString(mode));
            const QColor bg = tm->color(QStringLiteral("bg"));
            const QColor panel = tm->color(QStringLiteral("panel"));
            const QColor text = tm->color(QStringLiteral("text"));
            const QColor secondary = tm->color(QStringLiteral("textSecondary"));
            const QColor accent = tm->color(QStringLiteral("accent"));
            const QColor accentText = tm->color(QStringLiteral("accentText"));
            QVERIFY2(ThemeManager::contrastRatio(text, bg) >= 4.5, qPrintable(mode + " text/bg"));
            QVERIFY2(ThemeManager::contrastRatio(secondary, bg) >= 4.5, qPrintable(mode + " secondary/bg"));
            QVERIFY2(ThemeManager::contrastRatio(secondary, panel) >= 4.5, qPrintable(mode + " secondary/panel"));
            QVERIFY2(ThemeManager::contrastRatio(accentText, accent) >= 4.5, qPrintable(mode + " accentText/accent"));
            // Non-text contrast (WCAG 1.4.11): interactive control boundaries.
            const QColor borderControl = tm->color(QStringLiteral("borderControl"));
            const QColor bgAlt = tm->color(QStringLiteral("bgAlt"));
            QVERIFY2(ThemeManager::contrastRatio(borderControl, bg) >= 3.0, qPrintable(mode + " borderControl/bg"));
            QVERIFY2(ThemeManager::contrastRatio(borderControl, panel) >= 3.0, qPrintable(mode + " borderControl/panel"));
            QVERIFY2(ThemeManager::contrastRatio(borderControl, bgAlt) >= 3.0, qPrintable(mode + " borderControl/bgAlt"));
            QVERIFY2(ThemeManager::contrastRatio(accent, bg) >= 3.0, qPrintable(mode + " accent/bg"));
            QVERIFY2(ThemeManager::contrastRatio(accent, panel) >= 3.0, qPrintable(mode + " accent/panel"));
        }
    }

    void abFaderDetentAndSolo()
    {
        AbFader f;
        f.setReducedMotion(true);
        QCOMPARE(AbFader::snapDetent(0.49), 0.5);
        QCOMPARE(AbFader::snapDetent(0.51), 0.5);
        QCOMPARE(AbFader::snapDetent(0.47), 0.47);
        QCOMPARE(AbFader::snapDetent(0.0), 0.0);
        QCOMPARE(AbFader::snapDetent(1.0), 1.0);
        f.setValue(0.0);
        QCOMPARE(f.value(), 0.0);
        f.setValue(1.0);
        QCOMPARE(f.value(), 1.0);
    }

    void timelineZoomMath()
    {
        MainWindow w;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString wav = dir.path() + QStringLiteral("/z.wav");
        QVERIFY(ses::core::writeTestWav(wav, 2.0));
        w.importFiles({ wav });
        qApp->processEvents();
        TimelineWidget* tl = w.timeline();
        QVERIFY(tl->zoom() > 0);

        const int64_t s = tl->sampleAtX(200);
        QVERIFY(std::abs(tl->xOfSample(s) - 200) <= 1);

        const int64_t anchor = tl->sampleAtX(300);
        tl->zoomAt(2.0, QPoint(300, 0));
        QVERIFY(std::abs(tl->sampleAtX(300) - anchor) <= 2);
        tl->zoomToFit();
        QVERIFY(tl->xOfSample(w.model().project().duration()) <= tl->viewport()->width());
    }

    void metersMoveAndDecayHonestly()
    {
        // Honest idle: with metering off, peaks are ignored — no fake signal.
        LevelMeter idle;
        idle.setPeak(0.5f);
        QCOMPARE(idle.level(), 0.0);
        QCOMPARE(idle.peakHold(), 0.0);

        LevelMeter m;
        m.setMeteringEnabled(true);
        m.setPeak(0.5f);
        QCOMPARE(m.level(), 0.5);
        QCOMPARE(m.peakHold(), 0.5);
        QVERIFY(!m.clip());
        m.setPeak(1.2f); // over full scale latches clip…
        QVERIFY(m.clip());

        // The master meter is the sink the 30 Hz drain feeds.
        ses::core::ProjectModel model;
        ses::core::Track t1; t1.id = QStringLiteral("t1"); t1.name = QStringLiteral("T1");
        ses::core::Track t2; t2.id = QStringLiteral("t2"); t2.name = QStringLiteral("T2");
        model.insertTrack(0, t1);
        model.insertTrack(1, t2);
        MixerPanel panel(&model);
        panel.setMeteringEnabled(true);
        QVERIFY(panel.masterMeter() != nullptr);
        QVERIFY(panel.masterMeter()->meteringEnabled());
        panel.setMasterPeak(0.25f);
        QCOMPARE(panel.masterMeter()->level(), 0.25);

        // P4: peak + RMS in one call; the RMS tick is a separate value.
        LevelMeter lr;
        lr.setMeteringEnabled(true);
        lr.setLevels(0.75f, 0.375f);
        QCOMPARE(lr.level(), 0.75);
        QCOMPARE(lr.rmsLevel(), 0.375);
        // With metering off, levels are ignored (honest idle).
        LevelMeter off;
        off.setLevels(0.8f, 0.4f);
        QCOMPARE(off.level(), 0.0);
        QCOMPARE(off.rmsLevel(), 0.0);

        // Per-track strips: levels by project track index land on that
        // strip's meter only; out-of-range is ignored (never fabricates a
        // meter for a track with no strip).
        QVERIFY(panel.trackMeter(0) != nullptr);
        QVERIFY(panel.trackMeter(1) != nullptr);
        QVERIFY(panel.trackMeter(99) == nullptr);
        panel.setTrackLevels(0, 0.625f, 0.3125f);
        QCOMPARE(panel.trackMeter(0)->level(), 0.625);
        QCOMPARE(panel.trackMeter(0)->rmsLevel(), 0.3125);
        QCOMPARE(panel.trackMeter(1)->level(), 0.0); // untouched strip stays idle
        panel.setTrackLevels(99, 0.9f, 0.9f); // must not crash or fabricate
        panel.setTrackLevels(-1, 0.9f, 0.9f);
        // Disabling metering drops every meter (master + per-track) to idle.
        panel.setMeteringEnabled(false);
        QCOMPARE(panel.masterMeter()->level(), 0.0);
        QCOMPARE(panel.masterMeter()->rmsLevel(), 0.0);
        // Re-enabling (recovery / device attached) revives them.
        panel.setMeteringEnabled(true);
        QVERIFY(panel.masterMeter()->meteringEnabled());
        panel.setMasterLevels(0.5f, 0.25f);
        QCOMPARE(panel.masterMeter()->level(), 0.5);
        QCOMPARE(panel.masterMeter()->rmsLevel(), 0.25);

        // Silence decays to zero — the bar never freezes at a stale level…
        QTRY_VERIFY_WITH_TIMEOUT(m.level() == 0.0 && m.peakHold() == 0.0, 5000);
        QVERIFY(!m.clip()); // …and the clip latch clears with the signal
        panel.setMeteringEnabled(false);
        QCOMPARE(panel.masterMeter()->level(), 0.0);
    }

    void telemetryDrainRunsAt30Hz()
    {
        // End-to-end plumbing: null-backend device → SpscRing → the 30 Hz
        // Transport drain → telemetryUpdated (the signal meters subscribe to).
        ses::core::ProjectModel model;
        ses::engine::DeviceEngine engine;
        if (!engine.openOnNullBackend())
            QSKIP("null audio backend unavailable");
        Transport transport(&model, &engine);
        int updates = 0;
        connect(&transport, &Transport::telemetryUpdated,
                [&updates](const ses::engine::Telemetry&) { ++updates; });
        transport.play();
        QTRY_VERIFY_WITH_TIMEOUT(updates >= 3, 2000); // several 30 Hz ticks
        QVERIFY(transport.playing());
        transport.stop();
    }

    void telemetryDrainAggregatesPeakAndRmsOffWidget()
    {
        // The 30 Hz window is reduced in Transport (off the widget path):
        // peak is the window maximum, RMS the power mean. Three block
        // entries with peaks 0.2/0.5/0.3 and RMS 0.1/0.4/0.2 aggregate to
        // peak 0.5 and RMS sqrt((0.01+0.16+0.04)/3) ≈ 0.2646; per-track
        // values are frame-weighted (256/256/512 project frames here).
        ses::core::ProjectModel model;
        FakeEngine engine;
        Transport transport(&model, &engine);
        ses::engine::Telemetry got{};
        int updates = 0;
        connect(&transport, &Transport::telemetryUpdated,
                [&](const ses::engine::Telemetry& t) { got = t; ++updates; });
        const auto entry = [](float masterPeak, float masterRms, float trackPeak,
                              float trackRms, uint32_t frames) {
            ses::engine::Telemetry t{};
            t.playhead = 100;
            t.masterPeak = masterPeak;
            t.masterRms = masterRms;
            t.trackCount = 1;
            t.trackPeak[0] = trackPeak;
            t.trackRms[0] = trackRms;
            t.trackFrames = frames;
            return t;
        };
        engine.telemetryQueue = { entry(0.2f, 0.1f, 0.2f, 0.1f, 256),
                                  entry(0.5f, 0.4f, 0.5f, 0.4f, 256),
                                  entry(0.3f, 0.2f, 0.3f, 0.2f, 512) };
        transport.play(); // starts the 33 ms drain timer
        QTRY_VERIFY_WITH_TIMEOUT(updates >= 1, 2000);
        transport.stop();
        QCOMPARE(got.masterPeak, 0.5f);
        QVERIFY(std::abs(got.masterRms - 0.2646f) < 0.001f);
        QCOMPARE(got.trackCount, uint8_t(1));
        QCOMPARE(got.trackPeak[0], 0.5f);
        // Frame-weighted: sqrt((0.01*256 + 0.16*256 + 0.04*512)/1024) ≈ 0.2499
        QVERIFY(std::abs(got.trackRms[0] - 0.2499f) < 0.001f);
        QCOMPARE(got.trackFrames, uint32_t(1024));
        QCOMPARE(got.playhead, int64_t(100)); // latest, not max
    }

    void deviceRecoveryCoalescesEventsAndRecovers()
    {
        int opens = 0;
        DeviceRecovery recovery([&opens] { return ++opens == 3; },
                                { 10, 10, 10, 10 });
        QSignalSpy interruptedSpy(&recovery, &DeviceRecovery::interrupted);
        QSignalSpy attemptSpy(&recovery, &DeviceRecovery::attemptStarted);
        QSignalSpy retrySpy(&recovery, &DeviceRecovery::retryScheduled);
        QSignalSpy recoveredSpy(&recovery, &DeviceRecovery::recovered);
        QSignalSpy failedSpy(&recovery, &DeviceRecovery::failed);

        recovery.handleEvent({ ses::engine::DeviceEvent::Rerouted });
        QCOMPARE(opens, 1); // the first reopen is immediate
        QVERIFY(recovery.active());
        QCOMPARE(recovery.attempt(), 1);
        recovery.handleEvent({ ses::engine::DeviceEvent::Stopped });
        recovery.handleEvent({ ses::engine::DeviceEvent::InterruptionBegan });
        QCOMPARE(opens, 1); // repeated notifications do not reset the backoff
        QCOMPARE(interruptedSpy.count(), 1);

        QTRY_COMPARE_WITH_TIMEOUT(opens, 3, 2000);
        QVERIFY(!recovery.active());
        QCOMPARE(attemptSpy.count(), 3);
        QCOMPARE(retrySpy.count(), 2);
        QCOMPARE(retrySpy.at(0).at(0).toInt(), 2);
        QCOMPARE(retrySpy.at(0).at(1).toInt(), 5);
        QCOMPARE(retrySpy.at(0).at(2).toInt(), 10);
        QCOMPARE(retrySpy.at(1).at(0).toInt(), 3);
        QCOMPARE(recoveredSpy.count(), 1);
        QCOMPARE(failedSpy.count(), 0);

        recovery.handleEvent({ ses::engine::DeviceEvent::Started });
        recovery.handleEvent({ ses::engine::DeviceEvent::InterruptionEnded });
        QCOMPARE(opens, 3); // non-loss events never trigger reopen
    }

    void deviceRecoveryIgnoresRequestedStop()
    {
        // miniaudio reports a user-requested Stop with the same notification as
        // a loss; only real losses while playback is expected trigger retries.
        int opens = 0;
        bool playing = false;
        DeviceRecovery recovery([&opens] { ++opens; return true; }, { 1, 1, 1, 1 });
        recovery.setPlaybackActive([&playing] { return playing; });
        QSignalSpy interruptedSpy(&recovery, &DeviceRecovery::interrupted);

        recovery.handleEvent({ ses::engine::DeviceEvent::Stopped });
        QCOMPARE(opens, 0);
        QCOMPARE(interruptedSpy.count(), 0);
        QVERIFY(!recovery.active());

        // A reroute is a real device change even while parked.
        recovery.handleEvent({ ses::engine::DeviceEvent::Rerouted });
        QCOMPARE(opens, 1);
        QCOMPARE(interruptedSpy.count(), 1);
        QVERIFY(!recovery.active());

        // While playing, Stopped is a genuine loss.
        playing = true;
        recovery.handleEvent({ ses::engine::DeviceEvent::Stopped });
        QCOMPARE(opens, 2);
        QCOMPARE(interruptedSpy.count(), 2);
        QVERIFY(!recovery.active());
    }

    void deviceRecoveryStopsAfterFiveFailures()
    {
        int opens = 0;
        DeviceRecovery recovery([&opens] { ++opens; return false; },
                                { 1, 1, 1, 1 });
        QSignalSpy attemptSpy(&recovery, &DeviceRecovery::attemptStarted);
        QSignalSpy failedSpy(&recovery, &DeviceRecovery::failed);
        recovery.handleEvent({ ses::engine::DeviceEvent::Stopped });
        QTRY_COMPARE_WITH_TIMEOUT(failedSpy.count(), 1, 2000);
        QCOMPARE(opens, 5);
        QCOMPARE(attemptSpy.count(), 5);
        QCOMPARE(attemptSpy.last().at(0).toInt(), 5);
        QCOMPARE(attemptSpy.last().at(1).toInt(), 5);
        QVERIFY(!recovery.active());
        QTest::qWait(15);
        QCOMPARE(opens, 5); // no unbounded background retry loop
    }

    void transportFreezesDuringDeviceLoss()
    {
        ses::core::ProjectModel model;
        ses::core::Clip clip;
        clip.length = model.project().sampleRate * 4;
        ses::core::Track track;
        track.clips.append(clip);
        model.project().tracks.append(track);

        FakeEngine engine;
        engine.st.playhead = 48000;
        Transport transport(&model, &engine);
        transport.play();
        QTRY_COMPARE_WITH_TIMEOUT(transport.playhead(), int64_t(48000), 1000);
        QVERIFY(!transport.previewMode());
        QVERIFY(transport.playing());

        engine.st.playhead = 52000;
        transport.preserveEngineState(); // last authoritative head before close
        QCOMPARE(transport.playhead(), int64_t(52000));
        engine.online = false;
        QTest::qWait(100);
        QCOMPARE(transport.playhead(), int64_t(52000)); // no silent preview clock
        QVERIFY(!transport.previewMode());
        QVERIFY(transport.playing());

        transport.play(); // idempotent while the user still expects playback
        transport.stop(); // user cancellation is honored even with no device
        QVERIFY(!transport.playing());
        transport.play();
        transport.usePreviewMode(); // only permanent failure enters preview
        QVERIFY(transport.previewMode());
        QTest::qWait(100);
        QVERIFY(transport.playhead() > 52000);
        transport.stop();
        QVERIFY(!transport.playing());
    }

    void appIconIsEmbeddedAndRenders()
    {
        // The WM shows its generic placeholder when this resource is missing or
        // the SVG engine can't render it (regression guard for the app icon).
        QVERIFY(QFile::exists(QStringLiteral(":/icon.svg")));
        const QIcon icon = ses::ui::appIcon();
        QVERIFY(!icon.isNull());
        const QImage img = icon.pixmap(QSize(64, 64)).toImage();
        QVERIFY(!img.isNull());
        bool anyVisible = false;
        for (int y = 0; y < img.height() && !anyVisible; ++y)
            for (int x = 0; x < img.width(); ++x)
                if (qAlpha(img.pixel(x, y)) > 0) {
                    anyVisible = true;
                    break;
                }
        QVERIFY(anyVisible); // real pixels, not a blank placeholder
    }

    void smokeJourney()
    {
        MainWindow w;
        const SmokeResult r = runSmoke(w);
        QVERIFY2(r.ok, qPrintable(r.detail));
    }

    void unreadableFileRejectedHonestly()
    {
        MainWindow w;
        w.importFiles({ QStringLiteral("/nonexistent/song.mp3") });
        QCOMPARE(w.model().project().clipCount(), 0); // no guessed clip
    }

    void shortcutGuard()
    {
        MainWindow w;
        w.show();
        qApp->processEvents();
        QLineEdit edit(&w);
        edit.show();
        edit.setFocus();
        qApp->processEvents();
        QVERIFY(QApplication::focusWidget() == &edit);
        QKeyEvent override1(QEvent::ShortcutOverride, Qt::Key_S, Qt::NoModifier);
        QApplication::sendEvent(qApp, &override1);
        QVERIFY(override1.isAccepted()); // text field keeps the key

        edit.clearFocus();
        qApp->processEvents();
        QKeyEvent override2(QEvent::ShortcutOverride, Qt::Key_S, Qt::NoModifier);
        QApplication::sendEvent(qApp, &override2);
        QVERIFY(!override2.isAccepted()); // app shortcut may fire
    }

    void waveformDrawsFromDecodedPeaks()
    {
        MainWindow w;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString wav = dir.path() + QStringLiteral("/wave.wav");
        QVERIFY(ses::core::writeTestWav(wav, 1.0));
        w.importFiles({ wav });
        w.decodePool().waitForDone();
        QVERIFY(w.mediaCache().contains(wav));

        TimelineWidget* tl = w.timeline();
        const QSize size = tl->viewport()->size();
        QVERIFY(size.width() > 0);
        QVERIFY(size.height() > 0);
        const auto render = [&] {
            // grab() runs the widget's paint path (viewport()->render() skips
            // QAbstractScrollArea's paint forwarding).
            return tl->grab().toImage();
        };

        // Without decoded peaks the same clip paints no waveform ...
        w.mediaCache().clear();
        const QImage withoutWave = render();
        // ... and the decoded peak LODs draw it (computeWavPeaks is gone).
        w.decodePool().request(wav);
        w.decodePool().waitForDone();
        const QImage withWave = render();
        QCOMPARE(withWave.size(), withoutWave.size());

        int changed = 0;
        for (int y = 0; y < withoutWave.height(); ++y)
            for (int x = 0; x < withoutWave.width(); ++x)
                if (withoutWave.pixel(x, y) != withWave.pixel(x, y))
                    ++changed;
        QVERIFY2(changed > 20,
                 qPrintable(QStringLiteral("waveform changed only %1 pixels").arg(changed)));
    }

    // P3: a media file that disappeared renders a labeled, hatched placeholder
    // instead of an indistinguishable blank clip.
    void missingMediaRendersPlaceholder()
    {
        MainWindow w;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString wav = dir.path() + QStringLiteral("/gone.wav");
        QVERIFY(ses::core::writeTestWav(wav, 1.0));
        w.importFiles({ wav });
        w.decodePool().waitForDone();

        TimelineWidget* tl = w.timeline();
        const auto warningPixels = [&](const QImage& img) {
            const QColor warning = ThemeManager::instance()->color(QStringLiteral("warning"));
            int hits = 0;
            for (int y = 0; y < img.height(); ++y)
                for (int x = 0; x < img.width(); ++x) {
                    const QColor c = img.pixelColor(x, y);
                    if (std::abs(c.red() - warning.red()) <= 12
                        && std::abs(c.green() - warning.green()) <= 12
                        && std::abs(c.blue() - warning.blue()) <= 12)
                        ++hits;
                }
            return hits;
        };

        const int before = warningPixels(tl->grab().toImage());
        QVERIFY(QFile::rename(wav, wav + QStringLiteral(".away")));
        // Any committed model change invalidates the timeline existence cache.
        w.model().setProjectName(QStringLiteral("Relink test"));
        qApp->processEvents();
        const int after = warningPixels(tl->grab().toImage());
        QVERIFY2(after > before + 20,
                 qPrintable(QStringLiteral("warning pixels before=%1 after=%2").arg(before).arg(after)));
    }

    // P2 task 3: every timeline gesture commits through the command catalog.
    void slipGesturePushesSlipCommand()
    {
        MainWindow w;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString wav = dir.path() + QStringLiteral("/slip.wav");
        QVERIFY(ses::core::writeTestWav(wav, 2.0));
        w.importFiles({ wav });
        qApp->processEvents();
        auto& model = w.model();
        TimelineWidget* tl = w.timeline();
        tl->setZoom(200.0); // offscreen viewport is narrow; a known zoom makes
        tl->horizontalScrollBar()->setValue(0); // the geometry deterministic

        // Make slip room: trim to sourceOffset 24000 / length 48000 first.
        const QString clipId = model.project().tracks[0].clips[0].id;
        model.push(new ses::core::TrimClipCommand(&model, clipId,
                                                  ses::core::ClipTrim{ 24000, 48000, 0 }));

        // Alt+drag the clip body = slip (pure source-offset, never snapped).
        const int cx = tl->xOfSample(24000);
        const int cy = tl->laneTop(0) + tl->trackHeight() / 2;
        sendMouse(tl, QEvent::MouseButtonPress, { cx, cy }, Qt::LeftButton, Qt::LeftButton, Qt::AltModifier);
        sendMouse(tl, QEvent::MouseMove, { cx + 30, cy }, Qt::NoButton, Qt::LeftButton, Qt::AltModifier);
        sendMouse(tl, QEvent::MouseButtonRelease, { cx + 30, cy }, Qt::LeftButton, Qt::NoButton, Qt::AltModifier);

        const int64_t slipped = int64_t(std::llround(30.0 / tl->zoom() * model.project().sampleRate));
        const ses::core::Clip after = model.clipCopy(clipId);
        QCOMPARE(after.sourceOffset, int64_t(24000) + slipped);
        QCOMPARE(after.length, int64_t(48000)); // slip never touches length/fades
        QCOMPARE(after.timelineStart, int64_t(0));
        QCOMPARE(after.fadeIn.length, int64_t(0));
        QCOMPARE(after.fadeOut.length, int64_t(0));

        // The gesture must push SlipClipCommand, not the clamping trim path.
        const QUndoCommand* top = model.undoStack().command(model.undoStack().index() - 1);
        QCOMPARE(top->id(), ses::core::SlipClipCommand::Id);
        model.undoStack().undo();
        QCOMPARE(model.clipCopy(clipId).sourceOffset, int64_t(24000));
        model.undoStack().redo();
        QCOMPARE(model.clipCopy(clipId).sourceOffset, int64_t(24000) + slipped);
    }

    void automationGesturesRoundTrip()
    {
        MainWindow w;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString wav = dir.path() + QStringLiteral("/auto.wav");
        QVERIFY(ses::core::writeTestWav(wav, 1.0));
        w.importFiles({ wav });
        qApp->processEvents();
        auto& model = w.model();
        TimelineWidget* tl = w.timeline();
        tl->setTool(Tool::Automation);
        tl->setSnap(false);

        // The strip mirrors valueToY/laneRange exactly (gain range 0..2).
        const int top = tl->laneTop(0) + tl->trackHeight() - 16;
        auto pointY = [&](double v) { return top + 3 + int(std::lround((1.0 - v / 2.0) * 10)); };

        // Click the "create lane" strip: one command creates lane + point.
        const QPoint click(tl->viewport()->width() / 2, pointY(1.0));
        sendMouse(tl, QEvent::MouseButtonPress, click, Qt::LeftButton, Qt::LeftButton);
        sendMouse(tl, QEvent::MouseButtonRelease, click, Qt::LeftButton, Qt::NoButton);
        QCOMPARE(model.project().tracks[0].automation.size(), 1);
        QCOMPARE(model.project().tracks[0].automation[0].target, QStringLiteral("track.gain"));
        QCOMPARE(model.project().tracks[0].automation[0].points.size(), 1);
        const int64_t t0 = model.project().tracks[0].automation[0].points[0].t;
        const double v0 = model.project().tracks[0].automation[0].points[0].value;

        // Undo drops the lane the click created; redo restores it.
        model.undoStack().undo();
        QCOMPARE(model.project().tracks[0].automation.size(), 0);
        model.undoStack().redo();
        QCOMPARE(model.project().tracks[0].automation.size(), 1);

        // Drag the point right+up, then a second value-only drag: chained drags
        // of the same point coalesce into one undo step.
        const int px = tl->xOfSample(t0);
        const int64_t moved = int64_t(std::llround(20.0 / tl->zoom() * model.project().sampleRate));
        sendMouse(tl, QEvent::MouseButtonPress, { px, pointY(v0) }, Qt::LeftButton, Qt::LeftButton);
        sendMouse(tl, QEvent::MouseMove, { px + 20, pointY(1.6) }, Qt::NoButton, Qt::LeftButton);
        sendMouse(tl, QEvent::MouseButtonRelease, { px + 20, pointY(1.6) }, Qt::LeftButton, Qt::NoButton);
        const auto& p1 = model.project().tracks[0].automation[0].points[0];
        QCOMPARE(p1.t, t0 + moved);
        QCOMPARE(p1.value, 1.6);
        const int afterFirstDrag = model.undoStack().index();

        sendMouse(tl, QEvent::MouseButtonPress, { tl->xOfSample(p1.t), pointY(1.6) },
                  Qt::LeftButton, Qt::LeftButton);
        sendMouse(tl, QEvent::MouseMove, { tl->xOfSample(p1.t), pointY(1.2) }, Qt::NoButton, Qt::LeftButton);
        sendMouse(tl, QEvent::MouseButtonRelease, { tl->xOfSample(p1.t), pointY(1.2) },
                  Qt::LeftButton, Qt::NoButton);
        QCOMPARE(model.project().tracks[0].automation[0].points[0].t, p1.t);
        QCOMPARE(model.project().tracks[0].automation[0].points[0].value, 1.2);
        QCOMPARE(model.undoStack().index(), afterFirstDrag); // merged, not appended

        // One undo restores the press point exactly.
        model.undoStack().undo();
        QCOMPARE(model.project().tracks[0].automation[0].points[0].t, t0);
        QCOMPARE(model.project().tracks[0].automation[0].points[0].value, v0);

        // Double-click deletes through RemoveAutomationPointsCommand.
        sendMouse(tl, QEvent::MouseButtonDblClick, { tl->xOfSample(t0), pointY(v0) },
                  Qt::LeftButton, Qt::LeftButton);
        QCOMPARE(model.project().tracks[0].automation[0].points.size(), 0);
        model.undoStack().undo();
        QCOMPARE(model.project().tracks[0].automation[0].points.size(), 1);
    }

    void fadeContextMenuSetsCurve()
    {
        MainWindow w;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString wav = dir.path() + QStringLiteral("/fade.wav");
        QVERIFY(ses::core::writeTestWav(wav, 1.0));
        w.importFiles({ wav });
        qApp->processEvents();
        auto& model = w.model();
        TimelineWidget* tl = w.timeline();

        const QString clipId = model.project().tracks[0].clips[0].id;
        model.push(new ses::core::SetFadeCommand(&model, clipId, true,
                                                 ses::core::Fade{ 2400, QStringLiteral("linear"), {} }));

        // Right-click the fade-in corner handle (top-left of the clip).
        const QPoint pos(4, tl->laneTop(0) + 11);
        QContextMenuEvent ev(QContextMenuEvent::Mouse, pos, tl->viewport()->mapToGlobal(pos),
                             Qt::NoModifier);
        QApplication::sendEvent(tl->viewport(), &ev);
        QMenu* menu = tl->findChild<QMenu*>();
        QVERIFY(menu);
        for (QAction* a : menu->actions()) {
            if (a->text() == QStringLiteral("Equal power")) {
                a->trigger();
                break;
            }
        }
        QCOMPARE(model.clipCopy(clipId).fadeIn.curve, QStringLiteral("equalPower"));
        QCOMPARE(model.clipCopy(clipId).fadeIn.length, int64_t(2400)); // length preserved
        model.undoStack().undo();
        QCOMPARE(model.clipCopy(clipId).fadeIn.curve, QStringLiteral("linear"));
    }

    // P4 slice-1 boundary surfaced (ROADMAP P4 "Remaining"): tracks beyond
    // the 32-track mixer cap play through the loose path (both buses, no
    // track FX/routing); the UI must say so at the controls and in the status
    // bar — label plus position, never color alone (§4.12).
    void mixerCapOverflowIsSurfaced()
    {
        MainWindow w;
        w.show();
        qApp->processEvents();
        MixerPanel* mixer = w.findChild<MixerPanel*>();
        QVERIFY(mixer);

        // Below the cap: routing chips are enabled with the normal tooltip.
        {
            ses::core::Track t;
            t.id = ses::core::newId();
            t.name = QStringLiteral("in cap");
            w.model().push(new ses::core::AddTrackCommand(&w.model(), t));
        }
        qApp->processEvents();
        QToolButton* inCapChip = mixer->routingChip(0);
        QVERIFY(inCapChip);
        QVERIFY(inCapChip->isEnabled());
        QCOMPARE(inCapChip->text(), QStringLiteral("AB"));

        // Fill up to and past the cap (32 strips + 2 overflow).
        const int cap = MixerPanel::mixerTrackCap();
        for (int i = w.model().project().tracks.size(); i < cap + 2; ++i) {
            ses::core::Track t;
            t.id = ses::core::newId();
            t.name = QStringLiteral("overflow %1").arg(i);
            w.model().push(new ses::core::AddTrackCommand(&w.model(), t));
        }
        qApp->processEvents();

        // Overflow chips read "–", are disabled (routing has no audible
        // effect there), and carry the explanatory tooltip.
        QToolButton* overflowChip = mixer->routingChip(cap + 1);
        QVERIFY(overflowChip);
        QVERIFY(!overflowChip->isEnabled());
        QCOMPARE(overflowChip->text(), QStringLiteral("\u2013"));
        QVERIFY2(overflowChip->toolTip().contains(QStringLiteral("both buses")),
                 qPrintable(overflowChip->toolTip()));
        // The last in-cap strip stays normal.
        QToolButton* lastInCap = mixer->routingChip(cap - 1);
        QVERIFY(lastInCap);
        QVERIFY(lastInCap->isEnabled());
        QCOMPARE(lastInCap->text(), QStringLiteral("AB"));

        // The status bar names the fallback and updates in place.
        QLabel* capBadge = nullptr;
        for (QLabel* lbl : w.statusBar()->findChildren<QLabel*>()) {
            if (lbl->toolTip().contains(QStringLiteral("real-time mixer processes the first 32 tracks")))
                capBadge = lbl;
        }
        QVERIFY(capBadge);
        QVERIFY(capBadge->isVisible());
        QVERIFY2(capBadge->text().contains(QStringLiteral("2 track(s) beyond 32")),
                 qPrintable(capBadge->text()));

        // Dropping back under the cap clears the warning.
        while (w.model().project().tracks.size() > cap) {
            w.model().undoStack().undo();
        }
        qApp->processEvents();
        QVERIFY(!capBadge->isVisible());
        QVERIFY(mixer->routingChip(0)->isEnabled());
    }

    void unknownAutomationTargetIsSurfaced()
    {
        MainWindow w;
        w.show();
        qApp->processEvents();

        QLabel* badge = nullptr;
        for (QLabel* lbl : w.statusBar()->findChildren<QLabel*>()) {
            if (lbl->toolTip().contains(QStringLiteral("cannot resolve")))
                badge = lbl;
        }
        QVERIFY(badge);

        // A recognized target never warns.
        auto& model = w.model();
        ses::core::Track t;
        t.id = ses::core::newId();
        t.name = QStringLiteral("auto");
        model.push(new ses::core::AddTrackCommand(&model, t));
        model.push(new ses::core::AddAutomationPointCommand(
            &model, t.id, QStringLiteral("lane1"), QStringLiteral("track.gain"), 1.0,
            ses::core::AutomationPoint{ 4800, 1.0 }));
        qApp->processEvents();
        QVERIFY(!badge->isVisible());

        // An unrecognized target is preserved in the model but surfaces as a
        // persistent warning that names the count (one fault, one notification).
        model.push(new ses::core::AddAutomationPointCommand(
            &model, t.id, QStringLiteral("lane2"), QStringLiteral("track.bogus"), 0.5,
            ses::core::AutomationPoint{ 9600, 0.5 }));
        qApp->processEvents();
        QVERIFY(badge->isVisible());
        QVERIFY2(badge->text().contains(QStringLiteral("1 unrecognized target")),
                 qPrintable(badge->text()));

        // A second unknown lane updates the same badge in place.
        model.push(new ses::core::AddAutomationPointCommand(
            &model, t.id, QStringLiteral("lane3"), QStringLiteral("master.gain2"), 0.5,
            ses::core::AutomationPoint{ 14400, 0.5 }));
        qApp->processEvents();
        QVERIFY2(badge->text().contains(QStringLiteral("2 unrecognized target(s)")),
                 qPrintable(badge->text()));

        // An fx path with a valid shape but an absent id is known (it resolves
        // to nothing at plan build) and must not count as unrecognized.
        model.push(new ses::core::AddAutomationPointCommand(
            &model, t.id, QStringLiteral("lane4"), QStringLiteral("fx.absent.gain"), 1.0,
            ses::core::AutomationPoint{ 19200, 1.0 }));
        qApp->processEvents();
        QVERIFY2(badge->text().contains(QStringLiteral("2 unrecognized target(s)")),
                 qPrintable(badge->text()));

        // Undoing the unknown lanes hides the badge again.
        model.undoStack().undo();
        model.undoStack().undo();
        model.undoStack().undo();
        model.undoStack().undo();
        qApp->processEvents();
        QVERIFY(!badge->isVisible());
    }
};

QTEST_MAIN(TestUi)
#include "tst_ui.moc"