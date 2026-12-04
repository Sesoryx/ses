#pragma once
// Mixer — collapsible bottom strip panel (§10.1/§10.11). Gain fader, pan,
// M/S, A/B routing chip per track + master strip. Per-track and master
// meters are fed by the 30 Hz engine telemetry drain (P1 task 4, P4): the
// RT thread reduces peak/RMS per track and the master, Transport aggregates
// the 30 Hz window, and the widgets only display the result.

#include "core/model/ProjectModel.h"
#include "core/render/RenderPlan.h"

#include <QHash>
#include <QTimer>
#include <QVector>
#include <QWidget>

class QLabel;
class QSlider;
class QToolButton;
class QHBoxLayout;

namespace ses::ui {

// Vertical peak meter. Honest by construction: with metering disabled it draws
// an idle groove and ignores peaks; when telemetry stops the bar decays on its
// own timer, so a frozen "live" meter is impossible.
class LevelMeter : public QWidget {
public:
    explicit LevelMeter(QWidget* parent = nullptr);

    void setMeteringEnabled(bool on);
    bool meteringEnabled() const { return metering_; }

    void setPeak(float linearPeak); // GUI thread, from engine telemetry
    // Peak + RMS in one call (the telemetry batch carries both). setPeak()
    // keeps the RMS tick at the peak for legacy callers/tests.
    void setLevels(float linearPeak, float linearRms);
    double level() const { return level_; } // displayed peak level (>1 = over full scale)
    double rmsLevel() const { return rms_; } // displayed RMS level
    double peakHold() const { return hold_; }
    bool clip() const { return clip_; }

protected:
    void paintEvent(QPaintEvent* ev) override;

private:
    void decayTick();

    QTimer decay_;
    double level_ = 0.0;
    double rms_ = 0.0;
    double hold_ = 0.0;
    int holdAge_ = 0;
    bool metering_ = false;
    bool clip_ = false;
};

class MixerPanel : public QWidget {
    Q_OBJECT
public:
    explicit MixerPanel(core::ProjectModel* model, QWidget* parent = nullptr);

    // The RT mixer's fixed track capacity (P4 slice 1): strips past this
    // index run the loose path (both buses, no track FX/routing), surfaced
    // honestly on the strip and in the status bar (ROADMAP §4.12).
    static constexpr int mixerTrackCap() { return core::PlanMix::kMaxTracks; }

    LevelMeter* masterMeter() const { return masterMeter_; }
    // Per-track meter by project track index (nullptr when out of range).
    LevelMeter* trackMeter(int trackIndex) const;
    // The A/B routing chip of the strip at a project track index (nullptr
    // when out of range). Exposed for the honest-cap-surface tests.
    QToolButton* routingChip(int trackIndex) const;

public slots:
    void setMasterPeak(float linearPeak); // engine telemetry (30 Hz, via Transport)
    void setMasterLevels(float linearPeak, float linearRms);
    // Per-track telemetry by project track index (post-chain peak/RMS).
    // Out-of-range indices (e.g. past the 32-track mixer cap) are ignored.
    void setTrackLevels(int trackIndex, float linearPeak, float linearRms);
    void setMeteringEnabled(bool on);     // real engine attached → live meters

private:
    struct Strip {
        QLabel* name = nullptr;
        QLabel* db = nullptr;
        LevelMeter* meter = nullptr;
        QSlider* gain = nullptr;
        QSlider* pan = nullptr;
        QToolButton* mute = nullptr;
        QToolButton* solo = nullptr;
        QToolButton* chip = nullptr;
    };
    void rebuild();
    void refresh();
    QWidget* makeStrip(const core::Track& t);
    QWidget* makeMasterStrip();

    core::ProjectModel* model_;
    QWidget* container_ = nullptr;
    QHBoxLayout* layout_ = nullptr;
    QHash<QString, Strip> strips_;
    QVector<QString> stripOrder_; // track ids in strip order (index → id)
    LevelMeter* masterMeter_ = nullptr;
    bool meteringEnabled_ = false;
};

} // namespace ses::ui