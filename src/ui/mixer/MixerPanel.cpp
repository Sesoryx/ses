#include "ui/mixer/MixerPanel.h"

#include "core/commands/Commands.h"
#include "ui/theme/Metrics.h"
#include "ui/theme/ThemeManager.h"

#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QScrollArea>
#include <QSlider>
#include <QStyle>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace ses::ui {

namespace {

QString dbLabel(double gain)
{
    if (gain <= 0.0001)
        return QStringLiteral("-∞ dB");
    const double db = 20.0 * std::log10(gain);
    return QStringLiteral("%1%2 dB").arg(db >= 0 ? "+" : "").arg(db, 0, 'f', 1);
}

} // namespace

// ---- LevelMeter (P1 task 4) ----------------------------------------------------------

LevelMeter::LevelMeter(QWidget* parent)
    : QWidget(parent)
{
    setFixedWidth(6);
    setMinimumHeight(90);
    decay_.setInterval(33); // falls between 30 Hz telemetry updates
    connect(&decay_, &QTimer::timeout, this, &LevelMeter::decayTick);
}

void LevelMeter::setMeteringEnabled(bool on)
{
    metering_ = on;
    level_ = rms_ = hold_ = 0.0;
    holdAge_ = 0;
    clip_ = false;
    if (!on)
        decay_.stop();
    update();
}

void LevelMeter::setPeak(float linearPeak)
{
    setLevels(linearPeak, linearPeak);
}

void LevelMeter::setLevels(float linearPeak, float linearRms)
{
    if (!metering_)
        return; // honest idle: no metering, no signal
    const double p = std::clamp(double(linearPeak), 0.0, 4.0);
    const double r = std::clamp(double(linearRms), 0.0, 4.0);
    level_ = p;
    rms_ = r;
    if (p >= hold_) {
        hold_ = p;
        holdAge_ = 0;
    }
    if (p >= 1.0)
        clip_ = true;
    if (level_ == 0.0 && rms_ == 0.0 && hold_ == 0.0)
        return; // silence: nothing visible changes and nothing decays — no repaint
    if (!decay_.isActive())
        decay_.start();
    update();
}

void LevelMeter::decayTick()
{
    // The bar falls on its own — silence (or a dead device) can never freeze a
    // stale "live" level. Peak hold sticks ~1 s, then falls too.
    level_ *= 0.70;
    rms_ *= 0.70;
    if (level_ < 0.0005)
        level_ = 0.0;
    if (rms_ < 0.0005)
        rms_ = 0.0;
    if (++holdAge_ > 30)
        hold_ *= 0.85;
    if (hold_ < 0.0005) {
        hold_ = 0.0;
        clip_ = false; // clip latch clears once the signal is fully gone
    }
    if (level_ == 0.0 && rms_ == 0.0 && hold_ == 0.0)
        decay_.stop();
    update();
}

void LevelMeter::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    ThemeManager* th = ThemeManager::instance();
    const int r = metrics::radiusSmall() / 2;
    p.setPen(QPen(th->color(QStringLiteral("border")), 1));
    p.setBrush(th->color(QStringLiteral("bgAlt")));
    p.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), r, r);
    if (!metering_) {
        // Idle groove: no fake signal.
        p.setPen(th->color(QStringLiteral("textTertiary")));
        QFont f = font();
        f.setPixelSize(metrics::fontMicro());
        p.setFont(f);
        p.drawText(rect(), Qt::AlignCenter, QStringLiteral("–"));
        return;
    }
    // dB-scaled fill: −60 dB floor … 0 dBFS at the top.
    const auto norm = [](double linear) {
        const double db = 20.0 * std::log10(std::max(1e-6, std::min(linear, 4.0)));
        return std::clamp((db + 60.0) / 60.0, 0.0, 1.0);
    };
    const QRectF inner = QRectF(rect()).adjusted(2, 2, -2, -2);
    const double lv = norm(level_);
    if (lv > 0.0) {
        QRectF bar = inner;
        bar.setTop(inner.bottom() - lv * inner.height());
        const QColor fill = level_ >= 1.0    ? th->color(QStringLiteral("danger"))
                            : level_ >= 0.5  ? th->color(QStringLiteral("warning"))
                                             : th->color(QStringLiteral("accent"));
        p.setPen(Qt::NoPen);
        p.setBrush(fill);
        p.drawRoundedRect(bar, 1.5, 1.5);
    }
    const double hv = norm(hold_);
    if (hv > 0.0) {
        const double y = inner.bottom() - hv * inner.height();
        p.fillRect(QRectF(inner.left(), y, inner.width(), 1.0),
                   th->color(QStringLiteral("text")));
    }
    // RMS tick: a short horizontal line at the RMS height, distinct from the
    // peak bar and the peak-hold line (shape + position, not color alone).
    const double rv = norm(rms_);
    if (rv > 0.0) {
        const double y = inner.bottom() - rv * inner.height();
        p.fillRect(QRectF(inner.left(), y, inner.width(), 2.0),
                   th->color(QStringLiteral("textSecondary")));
    }
    if (clip_)
        p.fillRect(QRectF(inner.left(), inner.top(), inner.width(), 2.0),
                   th->color(QStringLiteral("danger")));
}

MixerPanel::MixerPanel(core::ProjectModel* model, QWidget* parent)
    : QWidget(parent), model_(model)
{
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    auto* scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setFixedHeight(224);
    container_ = new QWidget(scroll);
    layout_ = new QHBoxLayout(container_);
    layout_->setContentsMargins(metrics::space(3), metrics::space(3), metrics::space(3),
                                metrics::space(3));
    layout_->setSpacing(metrics::space(3));
    scroll->setWidget(container_);
    outer->addWidget(scroll);

    connect(model_, &core::ProjectModel::structureChanged, this, &MixerPanel::rebuild);
    connect(model_, &core::ProjectModel::changed, this, &MixerPanel::refresh);
    rebuild();
}

QWidget* MixerPanel::makeStrip(const core::Track& t)
{
    auto* frame = new QFrame(container_);
    frame->setObjectName(QStringLiteral("Card"));
    frame->setProperty("kind", QStringLiteral("mixer"));
    frame->setFixedWidth(104);
    auto* vl = new QVBoxLayout(frame);
    vl->setContentsMargins(metrics::space(3), metrics::space(2), metrics::space(3),
                           metrics::space(2));
    vl->setSpacing(metrics::space(1));

    auto* name = new QLabel(t.name, frame);
    name->setAlignment(Qt::AlignCenter);
    name->setToolTip(t.name);
    QFont nf = name->font();
    nf.setPixelSize(metrics::fontSmall());
    nf.setBold(true);
    name->setFont(nf);

    auto* mid = new QHBoxLayout;
    mid->setSpacing(metrics::space(2));
    auto* meter = new LevelMeter(frame);
    meter->setMeteringEnabled(meteringEnabled_);
    meter->setToolTip(QStringLiteral("Track peak (bar) and RMS (tick) — live engine telemetry"));
    auto* gain = new QSlider(Qt::Vertical, frame);
    gain->setRange(0, 200);
    gain->setValue(int(t.gain * 100));
    gain->setToolTip(QStringLiteral("Track gain"));
    gain->setFocusPolicy(Qt::ClickFocus);
    connect(gain, &QSlider::valueChanged, this, [this, id = t.id](int v) {
        model_->push(new core::SetTrackParamCommand(model_, id, core::TrackField::Gain, v / 100.0));
    });
    mid->addWidget(meter);
    mid->addWidget(gain, 1);

    auto* db = new QLabel(dbLabel(t.gain), frame);
    db->setAlignment(Qt::AlignCenter);
    db->setProperty("role", QStringLiteral("secondary"));

    auto* pan = new QSlider(Qt::Horizontal, frame);
    pan->setRange(-100, 100);
    pan->setValue(int(t.pan * 100));
    pan->setToolTip(QStringLiteral("Pan"));
    pan->setFocusPolicy(Qt::ClickFocus);
    connect(pan, &QSlider::valueChanged, this, [this, id = t.id](int v) {
        model_->push(new core::SetTrackParamCommand(model_, id, core::TrackField::Pan, v / 100.0));
    });

    auto* btns = new QHBoxLayout;
    btns->setSpacing(metrics::space(1));
    auto* mute = new QToolButton(frame);
    mute->setProperty("variant", QStringLiteral("mini"));
    mute->setProperty("kind", QStringLiteral("mute"));
    mute->setText(QStringLiteral("M"));
    mute->setCheckable(true);
    mute->setMinimumSize(24, 24);
    connect(mute, &QToolButton::toggled, this, [this, id = t.id](bool on) {
        model_->push(new core::SetTrackParamCommand(model_, id, core::TrackField::Mute, on));
    });
    auto* solo = new QToolButton(frame);
    solo->setProperty("variant", QStringLiteral("mini"));
    solo->setProperty("kind", QStringLiteral("solo"));
    solo->setText(QStringLiteral("S"));
    solo->setCheckable(true);
    solo->setMinimumSize(24, 24);
    connect(solo, &QToolButton::toggled, this, [this, id = t.id](bool on) {
        model_->push(new core::SetTrackParamCommand(model_, id, core::TrackField::Solo, on));
    });
    auto* chip = new QToolButton(frame);
    chip->setProperty("variant", QStringLiteral("chip"));
    chip->setToolTip(QStringLiteral("A/B routing"));
    connect(chip, &QToolButton::clicked, this, [this, id = t.id] {
        const core::Track* tr = model_->project().trackById(id);
        if (!tr)
            return;
        const QString next = tr->abRouting == "both" ? "A" : (tr->abRouting == "A" ? "B" : "both");
        model_->push(new core::SetAbRoutingCommand(model_, id, next));
    });
    btns->addWidget(mute);
    btns->addWidget(solo);
    btns->addWidget(chip);

    vl->addWidget(name);
    vl->addLayout(mid, 1);
    vl->addWidget(db);
    vl->addWidget(pan);
    vl->addLayout(btns);

    strips_.insert(t.id, Strip{ name, db, meter, gain, pan, mute, solo, chip });
    return frame;
}

QWidget* MixerPanel::makeMasterStrip()
{
    auto* frame = new QFrame(container_);
    frame->setObjectName(QStringLiteral("Card"));
    frame->setProperty("kind", QStringLiteral("master"));
    frame->setFixedWidth(104);
    auto* vl = new QVBoxLayout(frame);
    vl->setContentsMargins(metrics::space(3), metrics::space(2), metrics::space(3),
                           metrics::space(2));
    vl->setSpacing(metrics::space(1));

    auto* name = new QLabel(QStringLiteral("MASTER"), frame);
    name->setAlignment(Qt::AlignCenter);
    QFont nf = name->font();
    nf.setPixelSize(metrics::fontSmall());
    nf.setBold(true);
    name->setFont(nf);

    auto* mid = new QHBoxLayout;
    mid->setSpacing(metrics::space(2));
    masterMeter_ = new LevelMeter(frame);
    masterMeter_->setMeteringEnabled(meteringEnabled_); // synced by setMeteringEnabled()
    masterMeter_->setToolTip(QStringLiteral("Master meter — activates with the audio engine"));
    mid->addWidget(masterMeter_);
    auto* gain = new QSlider(Qt::Vertical, frame);
    gain->setRange(0, 200);
    gain->setValue(100);
    gain->setEnabled(false);
    gain->setToolTip(QStringLiteral("Master chain + limiter arrive with P4"));
    mid->addWidget(gain, 1);

    auto* lim = new QLabel(QStringLiteral("lim –0.3 dB"), frame);
    lim->setAlignment(Qt::AlignCenter);
    lim->setProperty("role", QStringLiteral("secondary"));
    lim->setToolTip(QStringLiteral("Master limiter (P4)"));

    auto* note = new QLabel(QStringLiteral("bus A/B"), frame);
    note->setAlignment(Qt::AlignCenter);
    note->setProperty("role", QStringLiteral("secondary"));

    vl->addWidget(name);
    vl->addLayout(mid, 1);
    vl->addWidget(lim);
    vl->addWidget(note);
    return frame;
}

void MixerPanel::rebuild()
{
    while (QLayoutItem* item = layout_->takeAt(0)) {
        if (QWidget* w = item->widget())
            w->deleteLater();
        delete item;
    }
    strips_.clear();
    stripOrder_.clear();
    for (const auto& t : model_->project().tracks) {
        layout_->addWidget(makeStrip(t));
        stripOrder_.append(t.id);
    }
    layout_->addWidget(makeMasterStrip());
    layout_->addStretch(1);
    refresh();
}

void MixerPanel::refresh()
{
    for (const auto& t : model_->project().tracks) {
        auto it = strips_.find(t.id);
        if (it == strips_.end())
            continue;
        const Strip& s = it.value();
        s.name->setText(t.name);
        s.db->setText(dbLabel(t.gain));
        s.gain->blockSignals(true);
        s.gain->setValue(int(t.gain * 100));
        s.gain->blockSignals(false);
        s.pan->blockSignals(true);
        s.pan->setValue(int(t.pan * 100));
        s.pan->blockSignals(false);
        s.mute->blockSignals(true);
        s.mute->setChecked(t.mute);
        s.mute->blockSignals(false);
        s.solo->blockSignals(true);
        s.solo->setChecked(t.solo);
        s.solo->blockSignals(false);
        s.chip->setProperty("route", t.abRouting);
        s.chip->style()->unpolish(s.chip);
        s.chip->style()->polish(s.chip);
    }

    // P4 slice 1 boundary surfaced (ROADMAP P4 Remaining): tracks beyond the
    // RT mixer's fixed 32-track capacity still play through the loose path
    // (both buses, no track FX or routing) instead of failing the plan. Each
    // overflow strip names the fallback on the chip itself — label plus
    // position, never color alone — and the routing chip is disabled because
    // A/B routing has no audible effect there.
    const int cap = mixerTrackCap();
    for (int i = 0; i < model_->project().tracks.size(); ++i) {
        const core::Track& t = model_->project().tracks[i];
        auto it = strips_.find(t.id);
        if (it == strips_.end())
            continue;
        const Strip& s = it.value();
        const bool capped = i >= cap;
        if (capped) {
            s.chip->setText(QStringLiteral("\u2013"));
            s.chip->setEnabled(false);
            s.chip->setToolTip(QStringLiteral(
                "Mixer capacity reached (first %1 tracks): this track plays both buses with no track FX or A/B routing.")
                                   .arg(cap));
        } else {
            const QString chipText = t.abRouting == "both" ? QStringLiteral("AB") : t.abRouting;
            s.chip->setText(chipText);
            s.chip->setEnabled(true);
            s.chip->setToolTip(QStringLiteral("A/B routing"));
        }
    }
}

void MixerPanel::setMasterPeak(float linearPeak)
{
    if (masterMeter_)
        masterMeter_->setPeak(linearPeak);
}

LevelMeter* MixerPanel::trackMeter(int trackIndex) const
{
    if (trackIndex < 0 || trackIndex >= stripOrder_.size())
        return nullptr;
    const auto it = strips_.find(stripOrder_[trackIndex]);
    return it != strips_.end() ? it.value().meter : nullptr;
}

QToolButton* MixerPanel::routingChip(int trackIndex) const
{
    if (trackIndex < 0 || trackIndex >= stripOrder_.size())
        return nullptr;
    const auto it = strips_.find(stripOrder_[trackIndex]);
    return it != strips_.end() ? it.value().chip : nullptr;
}

void MixerPanel::setMasterLevels(float linearPeak, float linearRms){
    if (masterMeter_)
        masterMeter_->setLevels(linearPeak, linearRms);
}

void MixerPanel::setTrackLevels(int trackIndex, float linearPeak, float linearRms)
{
    if (trackIndex < 0 || trackIndex >= stripOrder_.size())
        return; // out of range (e.g. past the mixer cap): ignore, never fabricate
    const auto it = strips_.find(stripOrder_[trackIndex]);
    if (it != strips_.end() && it.value().meter)
        it.value().meter->setLevels(linearPeak, linearRms);
}

void MixerPanel::setMeteringEnabled(bool on)
{
    meteringEnabled_ = on;
    if (masterMeter_) {
        masterMeter_->setMeteringEnabled(on);
        masterMeter_->setToolTip(on ? QStringLiteral("Master peak (bar) and RMS (tick) — live engine telemetry")
                                    : QStringLiteral("Master meter — activates with the audio engine"));
    }
    for (const Strip& s : strips_)
        if (s.meter)
            s.meter->setMeteringEnabled(on);
}

} // namespace ses::ui