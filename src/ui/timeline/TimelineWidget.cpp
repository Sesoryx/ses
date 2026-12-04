#include "ui/timeline/TimelineWidget.h"

#include "core/commands/Commands.h"
#include "core/render/Automation.h"
#include "core/render/FadeCurve.h"
#include "ui/theme/Metrics.h"
#include "ui/theme/ThemeManager.h"

#include <QAction>
#include <QApplication>
#include <QContextMenuEvent>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileInfo>
#include <QMenu>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QScrollBar>
#include <QUrl>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>

namespace ses::ui {

using core::AutomationLane;
using core::Clip;
using core::ClipTrim;
using core::Track;

namespace {
QColor blend(const QColor& a, const QColor& b, double t)
{
    return QColor(int(a.red() * (1 - t) + b.red() * t),
                  int(a.green() * (1 - t) + b.green() * t),
                  int(a.blue() * (1 - t) + b.blue() * t));
}
QColor alpha(QColor c, int a)
{
    c.setAlpha(a);
    return c;
}
} // namespace

TimelineWidget::TimelineWidget(core::ProjectModel* model, Transport* transport, QWidget* parent)
    : QAbstractScrollArea(parent), model_(model), transport_(transport)
{
    setMouseTracking(true);
    viewport()->setMouseTracking(true);
    viewport()->setAcceptDrops(true);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    horizontalScrollBar()->setSingleStep(24);
    verticalScrollBar()->setSingleStep(24);

    connect(model_, &core::ProjectModel::changed, this, [this] {
        existsCache_.clear();
        updateScrollbars();
        viewport()->update();
    });
    connect(model_, &core::ProjectModel::structureChanged, this, [this] {
        // Prune selection of clips that no longer exist.
        QStringList alive;
        for (const auto& id : selection_)
            if (model_->project().clipById(id))
                alive.append(id);
        if (alive.size() != selection_.size()) {
            selection_ = alive;
            emit selectionChanged(selection_);
        }
        existsCache_.clear();
        updateScrollbars();
        viewport()->update();
    });
    connect(transport_, &Transport::playheadChanged, this, [this](int64_t) { viewport()->update(); });
    connect(transport_, &Transport::loopChanged, this, [this](bool) { viewport()->update(); });
    connect(ThemeManager::instance(), &ThemeManager::themeChanged, this, [this] { viewport()->update(); });

    updateScrollbars();
}

void TimelineWidget::setTool(Tool t)
{
    tool_ = t;
    viewport()->setCursor(t == Tool::Razor ? Qt::CrossCursor : Qt::ArrowCursor);
    viewport()->update();
}

// ---- coordinates ---------------------------------------------------------------

int64_t TimelineWidget::sampleAtX(int viewportX) const
{
    const double sec = (viewportX + horizontalScrollBar()->value()) / pxPerSec_;
    return std::max<int64_t>(0, std::llround(sec * model_->project().sampleRate));
}

int TimelineWidget::xOfSample(int64_t sample) const
{
    return int(double(sample) / model_->project().sampleRate * pxPerSec_) - horizontalScrollBar()->value();
}

int TimelineWidget::laneTop(int trackIndex) const
{
    return kRulerHeight + trackIndex * trackH_ - verticalScrollBar()->value();
}

int TimelineWidget::trackAtY(int y) const
{
    if (y < kRulerHeight)
        return -1;
    const int i = (y - kRulerHeight + verticalScrollBar()->value()) / trackH_;
    return (i >= 0 && i < model_->project().tracks.size()) ? i : -1;
}

double TimelineWidget::niceStepSec() const
{
    static const double steps[] = { 0.001, 0.002, 0.005, 0.01, 0.02, 0.05, 0.1, 0.2, 0.5,
                                    1, 2, 5, 10, 15, 30, 60, 120, 300, 600 };
    for (double s : steps)
        if (s * pxPerSec_ >= 80)
            return s;
    return 1200;
}

QString TimelineWidget::timeLabel(double sec) const
{
    if (pxPerSec_ > 4000) {
        return QString::number(int64_t(sec * model_->project().sampleRate));
    }
    const int64_t ms = int64_t(std::llround(sec * 1000.0));
    const int64_t m = ms / 60000;
    const int64_t s = (ms / 1000) % 60;
    const int64_t mm = ms % 1000;
    if (m > 0)
        return QStringLiteral("%1:%2.%3").arg(m).arg(s, 2, 10, QLatin1Char('0')).arg(mm, 3, 10, QLatin1Char('0'));
    return QStringLiteral("%1.%2").arg(s).arg(mm, 3, 10, QLatin1Char('0'));
}

void TimelineWidget::updateScrollbars()
{
    const auto& proj = model_->project();
    const int64_t dur = std::max<int64_t>(proj.duration(), proj.sampleRate * 10);
    const int contentW = int(double(dur) / proj.sampleRate * pxPerSec_) + 240;
    horizontalScrollBar()->setRange(0, std::max(0, contentW - viewport()->width()));
    horizontalScrollBar()->setPageStep(viewport()->width());
    const int contentH = int(proj.tracks.size()) * trackH_ + metrics::space(7) + metrics::space(4);
    verticalScrollBar()->setRange(0, std::max(0, contentH - (viewport()->height() - kRulerHeight)));
    verticalScrollBar()->setPageStep(std::max(1, viewport()->height() - kRulerHeight));
}

// ---- zoom ------------------------------------------------------------------------

void TimelineWidget::setZoom(double pxPerSec)
{
    zoomAt(pxPerSec / pxPerSec_, QPoint(viewport()->width() / 2, 0));
}

void TimelineWidget::zoomAt(double factor, QPoint viewportPos)
{
    const int64_t anchor = sampleAtX(viewportPos.x());
    pxPerSec_ = std::clamp(pxPerSec_ * factor, 2.0, 20000.0);
    updateScrollbars();
    const int target = int(double(anchor) / model_->project().sampleRate * pxPerSec_) - viewportPos.x();
    horizontalScrollBar()->setValue(std::clamp(target, 0, horizontalScrollBar()->maximum()));
    emit zoomChanged(pxPerSec_);
    viewport()->update();
}

void TimelineWidget::zoomToFit()
{
    const int64_t dur = model_->project().duration();
    if (dur <= 0)
        return;
    const double sec = double(dur) / model_->project().sampleRate;
    pxPerSec_ = std::clamp((viewport()->width() - metrics::space(7)) / sec, 2.0, 20000.0);
    horizontalScrollBar()->setValue(0);
    updateScrollbars();
    emit zoomChanged(pxPerSec_);
    viewport()->update();
}

void TimelineWidget::setTrackHeight(int h)
{
    trackH_ = std::clamp(h, 56, 160);
    updateScrollbars();
    viewport()->update();
}

// ---- selection ---------------------------------------------------------------------

void TimelineWidget::selectClips(const QStringList& ids)
{
    selection_ = ids;
    emit selectionChanged(selection_);
    viewport()->update();
}

void TimelineWidget::clearSelection()
{
    if (!selection_.isEmpty()) {
        selection_.clear();
        emit selectionChanged(selection_);
        viewport()->update();
    }
}

void TimelineWidget::selectAll()
{
    QStringList all;
    for (const auto& t : model_->project().tracks)
        for (const auto& c : t.clips)
            all.append(c.id);
    selectClips(all);
}

// ---- painting ------------------------------------------------------------------------

void TimelineWidget::paintEvent(QPaintEvent*)
{
    QPainter p(viewport());
    p.setRenderHint(QPainter::Antialiasing);
    ThemeManager* th = ThemeManager::instance();
    const auto& proj = model_->project();
    const int W = viewport()->width();
    const int H = viewport()->height();

    p.fillRect(viewport()->rect(), th->color(QStringLiteral("bg")));

    // Lane backgrounds + grid (under clips).
    const double step = niceStepSec();
    const double startSec = horizontalScrollBar()->value() / pxPerSec_;
    const QColor bgAlt = th->color(QStringLiteral("bgAlt"));
    const QColor border = th->color(QStringLiteral("border"));
    for (int i = 0; i < proj.tracks.size(); ++i) {
        const int y = laneTop(i);
        if (y + trackH_ < kRulerHeight || y > H)
            continue;
        if (i % 2 == 1)
            p.fillRect(QRect(0, y, W, trackH_), bgAlt);
        p.setPen(alpha(border, 190));
        p.drawLine(0, y + trackH_ - 1, W, y + trackH_ - 1);
    }
    p.setPen(QPen(th->color(QStringLiteral("grid")), 1));
    for (double t = std::floor(startSec / step) * step; t * pxPerSec_ - horizontalScrollBar()->value() < W; t += step) {
        const int x = int(t * pxPerSec_) - horizontalScrollBar()->value();
        if (x >= 0)
            p.drawLine(x, kRulerHeight, x, H);
    }

    // Clips.
    const int64_t s0 = sampleAtX(0);
    const int64_t s1 = sampleAtX(W);
    for (int i = 0; i < proj.tracks.size(); ++i) {
        const int y = laneTop(i);
        if (y + trackH_ < kRulerHeight || y > H)
            continue;
        const Track& track = proj.tracks[i];
        for (const auto& clip : track.clips) {
            const ClipTrim tr = preview_.value(clip.id, ClipTrim{ clip.sourceOffset, clip.length, clip.timelineStart });
            if (tr.timelineStart + tr.length < s0 || tr.timelineStart > s1)
                continue;
            drawClip(p, track, clip, y);
        }
    }

    // Automation overlay (drawn when the automation tool is active so the
    // advanced editor appears in context, DESIGN §10.9 progressive disclosure).
    if (tool_ == Tool::Automation)
        drawAutomation(p);

    // Loop band in ruler.
    if (transport_->loop() && transport_->loopEnd() > transport_->loopStart()) {
        const int lx = xOfSample(transport_->loopStart());
        const int rx = xOfSample(transport_->loopEnd());
        p.fillRect(QRect(lx, 0, rx - lx, kRulerHeight), alpha(th->color(QStringLiteral("accent")), 36));
        p.setPen(QPen(th->color(QStringLiteral("accent")), 1));
        p.drawLine(lx, 0, lx, kRulerHeight);
        p.drawLine(rx, 0, rx, kRulerHeight);
    }

    drawRuler(p);

    // Playhead (glides at the 30 Hz telemetry rate).
    const int px = xOfSample(transport_->playhead());
    if (px >= 0 && px <= W) {
        const QColor ph = th->color(QStringLiteral("playhead"));
        p.setPen(QPen(ph, 1.5));
        p.drawLine(QPointF(px + 0.5, kRulerHeight), QPointF(px + 0.5, H));
        p.setPen(Qt::NoPen);
        p.setBrush(ph);
        const QPointF tri[] = { QPointF(px - 5, kRulerHeight - 9), QPointF(px + 5, kRulerHeight - 9), QPointF(px, kRulerHeight) };
        p.drawPolygon(tri, 3);
    }

    // Marquee.
    if (drag_ == Drag::Marquee && !marquee_.isNull()) {
        p.setBrush(alpha(th->color(QStringLiteral("selection")), 40));
        p.setPen(QPen(th->color(QStringLiteral("selection")), 1));
        p.drawRect(marquee_);
    }
}

void TimelineWidget::drawRuler(QPainter& p)
{
    ThemeManager* th = ThemeManager::instance();
    const int W = viewport()->width();
    p.fillRect(QRect(0, 0, W, kRulerHeight), th->color(QStringLiteral("panel")));
    p.setPen(th->color(QStringLiteral("border")));
    p.drawLine(0, kRulerHeight - 1, W, kRulerHeight - 1);

    const double step = niceStepSec();
    const double startSec = horizontalScrollBar()->value() / pxPerSec_;
    QFont f = font();
    f.setPixelSize(metrics::fontMicro());
    p.setFont(f);
    for (double t = std::floor(startSec / step) * step; t * pxPerSec_ - horizontalScrollBar()->value() < W; t += step) {
        const int x = int(t * pxPerSec_) - horizontalScrollBar()->value();
        if (x < 0)
            continue;
        p.setPen(th->color(QStringLiteral("ruler")));
        p.drawLine(x, kRulerHeight - 9, x, kRulerHeight - 1);
        p.drawText(x + 4, 15, timeLabel(t));
        // Minor ticks.
        for (int k = 1; k < 5; ++k) {
            const int mx = int((t + step * k / 5.0) * pxPerSec_) - horizontalScrollBar()->value();
            if (mx >= 0 && mx < W)
                p.drawLine(mx, kRulerHeight - 4, mx, kRulerHeight - 1);
        }
    }
}

void TimelineWidget::drawClip(QPainter& p, const Track& track, const Clip& clip, int laneY)
{
    ThemeManager* th = ThemeManager::instance();
    const auto& proj = model_->project();
    const double rate = proj.sampleRate;
    const ClipTrim tr = preview_.value(clip.id, ClipTrim{ clip.sourceOffset, clip.length, clip.timelineStart });
    const double x = xOfSample(tr.timelineStart);
    const double w = std::max(2.0, double(tr.length) / rate * pxPerSec_);
    const QRectF r(x, laneY + 6, w, trackH_ - 12);
    const int radius = metrics::radiusSmall();

    QColor fill = blend(th->color(QStringLiteral("clipFill")), QColor(track.color), 0.14);
    if (clip.muted)
        fill = blend(fill, th->color(QStringLiteral("bg")), 0.55);
    p.setPen(Qt::NoPen);
    p.setBrush(fill);
    p.drawRoundedRect(r, radius, radius);

    // Track-color identity strip.
    p.setPen(Qt::NoPen);
    p.setBrush(alpha(QColor(track.color), 190));
    p.drawRoundedRect(QRectF(x, laneY + 6, w, 2), 1, 1);

    // Waveform (decoded peak-LOD blit, P1 task 5): pick the pyramid level
    // whose buckets fit one pixel column and fold the few it spans per column.
    const core::MediaItem* media = proj.mediaById(clip.mediaId);
    const bool missing = media && !media->path.isEmpty() && !mediaFileExists(media->path);
    const double cy = r.center().y();
    const double halfH = (r.height() - 12) / 2.0;
    if (media && !missing && media->frames > 0) {
        const std::shared_ptr<const core::AudioBuffer> buffer =
            mediaCache_ ? mediaCache_->find(media->path) : nullptr;
        // Long-file clips carry their peaks in the StreamingCache instead
        // (P2 task 4): a streaming entry with scanned peaks draws the same
        // waveform without holding a whole PCM arena.
        std::shared_ptr<core::StreamingMedia> streamMedia =
            (!buffer && streamingCache_) ? streamingCache_->find(media->path) : nullptr;
        const core::PeakPyramid* peaks =
            (buffer && buffer->peaks.valid()) ? &buffer->peaks
            : ((streamMedia && streamMedia->peaksReady && streamMedia->peaks.valid())
                   ? &streamMedia->peaks
                   : nullptr);
        if (peaks) {
            const int64_t spb = std::max<int64_t>(1, int64_t(rate / pxPerSec_));
            const core::PeakLevel& level = peaks->pickLevel(spb);
            p.setPen(QPen(th->color(QStringLiteral("waveform")), 1));
            const int c0 = int(std::max(r.left(), 0.0));
            const int c1 = int(std::min(r.right(), double(viewport()->width())));
            const int64_t span = level.samplesPerBucket;
            for (int col = c0; col < c1; ++col) {
                const int64_t s0 = tr.sourceOffset + int64_t((col - x) / pxPerSec_ * rate);
                const int64_t s1 = std::max(
                    s0 + 1, tr.sourceOffset + int64_t((col + 1 - x) / pxPerSec_ * rate));
                int64_t b0 = s0 / span;
                int64_t b1 = (s1 - 1) / span;
                if (b1 < 0 || b0 >= level.min.size())
                    continue;
                b0 = std::max<int64_t>(b0, 0);
                b1 = std::min<int64_t>(b1, level.min.size() - 1);
                float mn = level.min[int(b0)];
                float mx = level.max[int(b0)];
                for (int64_t b = b0 + 1; b <= b1; ++b) {
                    mn = std::min(mn, level.min[int(b)]);
                    mx = std::max(mx, level.max[int(b)]);
                }
                p.drawLine(QPointF(col + 0.5, cy - mx * halfH), QPointF(col + 0.5, cy - mn * halfH));
            }
        }
    } else if (missing) {
        // Missing media (P3): a labeled hatched placeholder, never a blank or
        // falsely silent clip. Playback skips it until it is relinked.
        p.save();
        p.setClipRect(r);
        p.setPen(QPen(alpha(th->color(QStringLiteral("warning")), 150), 1));
        for (double hx = r.left() - r.height(); hx < r.right(); hx += 9)
            p.drawLine(QPointF(std::max(hx, r.left()), r.bottom()),
                       QPointF(std::min(hx + r.height(), r.right()), r.top()));
        p.restore();
    } else {
        QFont df = font();
        df.setPixelSize(metrics::fontSmall());
        p.setFont(df);
        p.setPen(th->color(QStringLiteral("textTertiary")));
        p.drawText(r, Qt::AlignCenter, QStringLiteral("decode pending"));
    }

    // Fades: curve + shaded region + corner handle.
    const auto drawFade = [&](bool in) {
        const QString key = clip.id + (in ? QStringLiteral("|in") : QStringLiteral("|out"));
        const core::Fade fade = previewFades_.value(key, in ? clip.fadeIn : clip.fadeOut);
        if (fade.length <= 0)
            return;
        const double fw = std::min(w, double(fade.length) / rate * pxPerSec_);
        const auto curve = core::fadeCurveFromString(fade.curve);
        QPainterPath path;
        const int N = 16;
        for (int i = 0; i <= N; ++i) {
            const double t = double(i) / N;
            const double g = in ? core::fadeInGain(curve, t) : core::fadeOutGain(curve, t);
            const double px = in ? x + t * fw : x + w - t * fw;
            const double py = r.bottom() - g * r.height();
            if (i == 0)
                path.moveTo(px, py);
            else
                path.lineTo(px, py);
        }
        QPainterPath shade = path;
        if (in) {
            shade.lineTo(x + fw, r.top());
            shade.lineTo(x, r.top());
        } else {
            shade.lineTo(x + w - fw, r.top());
            shade.lineTo(x + w, r.top());
        }
        shade.closeSubpath();
        p.setPen(Qt::NoPen);
        p.setBrush(alpha(th->color(QStringLiteral("bg")), 140));
        p.drawPath(shade);
        p.setPen(QPen(th->color(QStringLiteral("waveformPeak")), 1.2));
        p.setBrush(Qt::NoBrush);
        p.drawPath(path);
        // Corner handle.
        const bool hot = hoverClip_ == clip.id && ((in && hoverKind_ == Drag::FadeIn) || (!in && hoverKind_ == Drag::FadeOut));
        p.setBrush(hot || selection_.contains(clip.id) ? th->color(QStringLiteral("accent")) : alpha(th->color(QStringLiteral("textSecondary")), 160));
        QPointF h[3];
        if (in) {
            h[0] = QPointF(x, r.top());
            h[1] = QPointF(x + 10, r.top());
            h[2] = QPointF(x, r.top() + 10);
        } else {
            h[0] = QPointF(x + w, r.top());
            h[1] = QPointF(x + w - 10, r.top());
            h[2] = QPointF(x + w, r.top() + 10);
        }
        p.drawPolygon(h, 3);
    };
    drawFade(true);
    drawFade(false);

    // Muted hatch.
    if (clip.muted) {
        p.setPen(QPen(alpha(th->color(QStringLiteral("border")), 160), 1));
        for (double hx = r.left() - r.height(); hx < r.right(); hx += 8)
            p.drawLine(QPointF(std::max(hx, r.left()), r.bottom()), QPointF(std::min(hx + r.height(), r.right()), r.top()));
    }

    // Name.
    QFont f = font();
    f.setPixelSize(metrics::fontSmall());
    p.setFont(f);
    p.setPen(clip.muted ? th->color(QStringLiteral("textSecondary")) : th->color(QStringLiteral("text")));
    const QString name = clip.name.isEmpty() ? QStringLiteral("(unnamed)") : clip.name;
    p.drawText(QRectF(x + 6, laneY + 10, w - 24, 14), Qt::AlignLeft | Qt::AlignVCenter,
               p.fontMetrics().elidedText(name, Qt::ElideRight, int(w - 24)));
    if (missing) {
        QFont mf = font();
        mf.setPixelSize(metrics::fontMicro());
        mf.setBold(true);
        p.setFont(mf);
        p.setPen(th->color(QStringLiteral("warning")));
        p.drawText(QRectF(x + 6, laneY + 25, std::max(0.0, w - 10), 12),
                   Qt::AlignLeft | Qt::AlignVCenter,
                   p.fontMetrics().elidedText(QStringLiteral("MEDIA MISSING"), Qt::ElideRight,
                                              int(std::max(0.0, w - 10))));
    }

    // A/B routing chip (color + letter, never color alone).
    if (track.abRouting != QLatin1String("both")) {
        const bool isA = track.abRouting == QLatin1String("A");
        p.setPen(isA ? th->color(QStringLiteral("accent")) : th->color(QStringLiteral("warning")));
        QFont bf = font();
        bf.setPixelSize(metrics::fontMicro());
        bf.setBold(true);
        p.setFont(bf);
        p.drawText(QRectF(x + w - 18, laneY + 10, 14, 14), Qt::AlignCenter, isA ? QStringLiteral("A") : QStringLiteral("B"));
    }

    // Hover affordance: a quiet outline on the clip body.
    if (hoverClip_ == clip.id && hoverKind_ == Drag::Move && !selection_.contains(clip.id)) {
        p.setPen(QPen(th->color(QStringLiteral("borderStrong")), 1));
        p.setBrush(Qt::NoBrush);
        p.drawRoundedRect(r.adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);
    }

    // Selection outline.
    if (selection_.contains(clip.id)) {
        p.setPen(QPen(th->color(QStringLiteral("selection")), 2));
        p.setBrush(Qt::NoBrush);
        p.drawRoundedRect(r.adjusted(-1, -1, 1, 1), radius, radius);
    }
}

bool TimelineWidget::mediaFileExists(const QString& path) const
{
    const auto it = existsCache_.constFind(path);
    if (it != existsCache_.constEnd())
        return it.value();
    const bool exists = !path.isEmpty() && QFileInfo::exists(path);
    existsCache_.insert(path, exists);
    return exists;
}

// ---- hit testing ---------------------------------------------------------------------

TimelineWidget::Hit TimelineWidget::hitTest(const QPoint& pos) const
{
    Hit h;
    if (pos.y() < kRulerHeight) {
        h.kind = Drag::Scrub;
        return h;
    }
    const int ti = trackAtY(pos.y());
    if (ti < 0)
        return h;
    h.track = ti;
    const Track& track = model_->project().tracks[ti];
    for (int i = int(track.clips.size()) - 1; i >= 0; --i) {
        const Clip& c = track.clips[i];
        const double x = xOfSample(c.timelineStart);
        const double w = std::max(2.0, double(c.length) / model_->project().sampleRate * pxPerSec_);
        const QRectF r(x, laneTop(ti) + 6, w, trackH_ - 12);
        if (!r.adjusted(-2, 0, 2, 0).contains(pos))
            continue;
        h.clipId = c.id;
        h.rect = r;
        const bool nearTop = pos.y() < r.top() + 13;
        if (nearTop && pos.x() < r.left() + 12 && c.fadeIn.length > 0)
            h.kind = Drag::FadeIn;
        else if (nearTop && pos.x() > r.right() - 12 && c.fadeOut.length > 0)
            h.kind = Drag::FadeOut;
        else if (pos.x() <= r.left() + 5)
            h.kind = Drag::TrimLeft;
        else if (pos.x() >= r.right() - 5)
            h.kind = Drag::TrimRight;
        else
            h.kind = Drag::Move;
        return h;
    }
    return h;
}

int64_t TimelineWidget::snapSample(int64_t sample, const QString& excludeClip) const
{
    const int64_t rate = model_->project().sampleRate;
    const int64_t threshold = int64_t(8.0 / pxPerSec_ * rate);
    int64_t best = sample;
    int64_t bestDist = threshold + 1;
    const auto consider = [&best, &bestDist, sample](int64_t t) {
        const int64_t d = std::abs(t - sample);
        if (d < bestDist) {
            bestDist = d;
            best = t;
        }
    };
    consider(0);
    consider(transport_->playhead());
    for (const auto& t : model_->project().tracks)
        for (const auto& c : t.clips) {
            if (c.id == excludeClip)
                continue;
            consider(c.timelineStart);
            consider(c.end());
        }
    const double step = niceStepSec();
    consider(int64_t(std::llround(sample / (step * rate)) * step * rate));
    return bestDist <= threshold ? best : sample;
}

// ---- automation overlay (P2 task 3) -------------------------------------------

// One 16 px strip per automation lane, stacked at the bottom of the track
// lane; a track without lanes shows one pseudo strip for its default lane
// (track.gain) so "click to create a lane" is discoverable.
QVector<TimelineWidget::AutoStrip> TimelineWidget::automationStrips(int trackIndex) const
{
    QVector<AutoStrip> strips;
    if (trackIndex < 0 || trackIndex >= model_->project().tracks.size())
        return strips;
    const Track& track = model_->project().tracks[trackIndex];
    constexpr int kStripH = 16;
    const int n = std::max<int>(1, track.automation.size());
    strips.reserve(n);
    const int base = laneTop(trackIndex) + trackH_ - n * kStripH;
    for (int j = 0; j < n; ++j) {
        AutoStrip s;
        s.rect = QRect(0, base + j * kStripH, viewport()->width(), kStripH);
        if (j < track.automation.size()) {
            const auto& lane = track.automation[j];
            s.laneId = lane.id;
            s.target = lane.target;
            s.defaultValue = lane.defaultValue;
        } else {
            s.pseudo = true;
            s.target = QStringLiteral("track.gain");
            s.defaultValue = 1.0;
        }
        strips.append(s);
    }
    return strips;
}

QPair<double, double> TimelineWidget::laneRange(const QString& target)
{
    if (target == QLatin1String("track.gain"))
        return { 0.0, 2.0 };
    if (target == QLatin1String("track.pan"))
        return { -1.0, 1.0 };
    return { 0.0, 1.0 };
}

int TimelineWidget::valueToY(const QRect& strip, const QPair<double, double>& range, double v)
{
    const double t = std::clamp((v - range.first) / (range.second - range.first), 0.0, 1.0);
    const int inner = std::max(1, strip.height() - 6);
    return strip.top() + 3 + int(std::lround((1.0 - t) * inner));
}

double TimelineWidget::yToValue(const QRect& strip, const QPair<double, double>& range, int y)
{
    const int inner = std::max(1, strip.height() - 6);
    const double t = std::clamp(1.0 - (y - strip.top() - 3) / double(inner), 0.0, 1.0);
    return range.first + t * (range.second - range.first);
}

TimelineWidget::AutoHit TimelineWidget::autoHitTest(const QPoint& pos) const
{
    AutoHit h;
    const int ti = trackAtY(pos.y());
    if (ti < 0)
        return h;
    h.track = ti;
    for (const AutoStrip& s : automationStrips(ti)) {
        if (!s.rect.contains(pos))
            continue;
        h.strip = s;
        h.value = yToValue(s.rect, laneRange(s.target), pos.y());
        if (s.pseudo)
            return h;
        const Track& track = model_->project().tracks[ti];
        for (const auto& lane : track.automation) {
            if (lane.id != s.laneId)
                continue;
            for (const auto& pt : lane.points) {
                const int px = xOfSample(pt.t);
                const int py = valueToY(s.rect, laneRange(s.target), pt.value);
                if (std::abs(px - pos.x()) <= 5 && std::abs(py - pos.y()) <= 5) {
                    h.onPoint = true;
                    h.t = pt.t;
                    return h;
                }
            }
        }
        return h;
    }
    return AutoHit{}; // in a track lane but not in a strip
}

void TimelineWidget::drawAutomation(QPainter& p)
{
    ThemeManager* th = ThemeManager::instance();
    const QColor laneColor = th->color(QStringLiteral("automation"));
    const QColor accent = th->color(QStringLiteral("accent"));
    const auto& proj = model_->project();
    const int W = viewport()->width();
    const int H = viewport()->height();
    const int64_t s0 = sampleAtX(0);
    const int64_t s1 = std::max<int64_t>(s0 + 1, sampleAtX(W));

    for (int i = 0; i < proj.tracks.size(); ++i) {
        const int yTop = laneTop(i);
        if (yTop + trackH_ < kRulerHeight || yTop > H)
            continue;
        const Track& track = proj.tracks[i];
        for (const AutoStrip& s : automationStrips(i)) {
            p.fillRect(s.rect, alpha(th->color(QStringLiteral("panel")), 140));
            p.setPen(QPen(alpha(laneColor, 90), 1));
            p.drawLine(s.rect.left(), s.rect.top(), s.rect.right(), s.rect.top());
            const auto range = laneRange(s.target);
            // P4 (ROADMAP Remaining): an automation lane whose target the plan
            // builder cannot resolve is preserved in the project but never
            // reaches the mixer (DESIGN §11.2). The strip says so in text and
            // draws the curve muted — never color alone (§4.12).
            const bool unknownTarget = !s.pseudo && !core::parseAutomationTarget(s.target).known();
            // Default-value midline (dashed) + short label.
            const int dy = valueToY(s.rect, range, s.defaultValue);
            p.setPen(QPen(alpha(laneColor, 60), 1, Qt::DashLine));
            p.drawLine(s.rect.left(), dy, s.rect.right(), dy);
            QFont f = font();
            f.setPixelSize(metrics::fontMicro());
            p.setFont(f);
            p.setPen(alpha(laneColor, 210));
            QString label;
            if (s.pseudo)
                label = QStringLiteral("gain —");
            else if (unknownTarget)
                label = QStringLiteral("%1 — unrecognized").arg(s.target);
            else
                label = s.target.section(QLatin1Char('.'), -1);
            p.drawText(s.rect.adjusted(4, 0, 0, 0), Qt::AlignLeft | Qt::AlignVCenter, label);
            if (s.pseudo)
                continue; // no polyline yet: the strip invites lane creation

            const AutomationLane* lane = nullptr;
            for (const auto& l : track.automation)
                if (l.id == s.laneId) {
                    lane = &l;
                    break;
                }
            if (!lane)
                continue;
            const bool gestureLane = auto_.active && auto_.laneId == s.laneId && auto_.trackId == track.id;

            // Polyline across the visible span, held flat outside the first
            // and last point; "step" segments render as a staircase, the rest
            // as straight ramps.
            // Polyline sampled from the shared core evaluator, one value per
            // visible column, so the drawn curve matches what the mixer and
            // bounce render (linear/step/exp, held flat outside the range).
            // An unrecognized target never affects audio: dashed + muted so
            // the inert curve cannot be mistaken for a live one.
            if (unknownTarget)
                p.setPen(QPen(alpha(laneColor, 110), 1.4, Qt::DashLine));
            else
                p.setPen(QPen(laneColor, 1.4));
            QPointF prev;
            bool have = false;
            for (int x = 0; x < W; ++x) {
                const int64_t t = sampleAtX(x);
                if (t < s0 || t > s1)
                    continue;
                const QPointF pt(xOfSample(t),
                               valueToY(s.rect, range,
                                        core::automationValueAt(lane->points,
                                         lane->defaultValue, t)));
                if (!have) {
                    prev = pt;
                    have = true;
                    continue;
                }
                p.drawLine(prev, pt);
                prev = pt;
            }

            // Points; the one under a live gesture draws at its preview spot.
            for (int k = 0; k < lane->points.size(); ++k) {
                const auto& pt = lane->points[k];
                if (gestureLane && drag_ == Drag::AutomationMove && pt.t == auto_.press.t)
                    continue;
                const int px = xOfSample(pt.t);
                const int py = valueToY(s.rect, range, pt.value);
                if (px < -6 || px > W + 6)
                    continue;
                p.setPen(Qt::NoPen);
                p.setBrush(unknownTarget ? alpha(laneColor, 150) : accent);
                p.drawEllipse(QPointF(px, py), 3.5, 3.5);
            }
            if (gestureLane && (drag_ == Drag::AutomationAdd || drag_ == Drag::AutomationMove)) {
                const int px = xOfSample(auto_.preview.t);
                const int py = valueToY(s.rect, range, auto_.preview.value);
                p.setPen(QPen(accent, 1.5));
                p.setBrush(alpha(accent, 90));
                p.drawEllipse(QPointF(px, py), 5, 5);
            }
        }
    }
}

void TimelineWidget::showFadeCurveMenu(const Hit& h, const QPoint& globalPos)
{
    const Clip c = model_->clipCopy(h.clipId);
    const bool in = h.kind == Drag::FadeIn;
    const core::Fade f = in ? c.fadeIn : c.fadeOut;
    QMenu* menu = new QMenu(tr("Fade curve"), this);
    menu->setAttribute(Qt::WA_DeleteOnClose);
    const struct { const char* id; const char* label; } curves[] = {
        { "linear", "Linear" }, { "equalPower", "Equal power" },
        { "exp", "Exponential" }, { "sCurve", "S-curve" },
    };
    for (const auto& cu : curves) {
        QAction* a = menu->addAction(QString::fromUtf8(cu.label));
        a->setCheckable(true);
        a->setChecked(f.curve == QLatin1String(cu.id));
        connect(a, &QAction::triggered, this, [this, h, in, id = QLatin1String(cu.id)] {
            const core::Fade cur = in ? model_->clipCopy(h.clipId).fadeIn
                                      : model_->clipCopy(h.clipId).fadeOut;
            if (cur.curve == id)
                return;
            core::Fade after;
            after.length = cur.length;
            after.curve = id;
            model_->push(new core::SetFadeCommand(model_, h.clipId, in, after));
        });
    }
    menu->popup(globalPos);
}

void TimelineWidget::showAutomationCurveMenu(const AutoHit& h, const QPoint& globalPos)
{
    const QString trackId = model_->project().tracks[h.track].id;
    core::AutomationPoint p;
    if (!model_->automationPoint(trackId, h.strip.laneId, h.t, &p))
        return;
    QMenu* menu = new QMenu(tr("Point curve"), this);
    menu->setAttribute(Qt::WA_DeleteOnClose);
    const struct { const char* id; const char* label; } curves[] = {
        { "linear", "Linear" }, { "exp", "Exponential" }, { "step", "Step" },
    };
    for (const auto& cu : curves) {
        QAction* a = menu->addAction(QString::fromUtf8(cu.label));
        a->setCheckable(true);
        a->setChecked(p.curve == QLatin1String(cu.id));
        connect(a, &QAction::triggered, this, [this, trackId, laneId = h.strip.laneId, p,
                                              id = QLatin1String(cu.id)] {
            if (p.curve == id)
                return;
            core::AutomationPoint after = p;
            after.curve = id;
            model_->push(new core::MoveAutomationPointCommand(model_, trackId, laneId, p.t, after));
        });
    }
    menu->popup(globalPos);
}

void TimelineWidget::applyHover(const QPoint& pos)
{
    const Hit h = hitTest(pos);
    QString clip;
    Drag kind = Drag::None;
    Qt::CursorShape cursor = Qt::ArrowCursor;
    if (tool_ == Tool::Razor) {
        cursor = Qt::CrossCursor;
    } else if (tool_ == Tool::Automation) {
        const AutoHit ah = autoHitTest(pos);
        cursor = ah.onPoint ? Qt::PointingHandCursor : Qt::ArrowCursor;
    } else if (h.kind == Drag::Scrub) {
        cursor = Qt::PointingHandCursor;
    } else if (!h.clipId.isEmpty()) {
        clip = h.clipId;
        kind = h.kind;
        switch (h.kind) {
        case Drag::TrimLeft:
        case Drag::TrimRight: cursor = Qt::SizeHorCursor; break;
        case Drag::FadeIn:
        case Drag::FadeOut: cursor = Qt::SizeBDiagCursor; break;
        default: cursor = Qt::SizeAllCursor; break;
        }
    }
    if (clip != hoverClip_ || kind != hoverKind_) {
        hoverClip_ = clip;
        hoverKind_ = kind;
        viewport()->update();
    }
    viewport()->setCursor(cursor);
}

// ---- mouse ---------------------------------------------------------------------------

void TimelineWidget::mousePressEvent(QMouseEvent* ev)
{
    if (ev->button() != Qt::LeftButton)
        return;
    const QPoint pos = ev->position().toPoint();
    pressPos_ = pos;
    const Hit h = hitTest(pos);

    if (h.kind == Drag::Scrub) {
        drag_ = Drag::Scrub;
        emit seekRequested(sampleAtX(pos.x()));
        return;
    }
    if (tool_ == Tool::Razor && !h.clipId.isEmpty()) {
        emit splitRequested(h.clipId, sampleAtX(pos.x()));
        return;
    }
    // Automation tool: the strips at the bottom of each track lane own the
    // click. One press is either "add a point here" or "grab a point";
    // both commit through the command catalog on release (drag coalescing).
    if (tool_ == Tool::Automation) {
        const AutoHit ah = autoHitTest(pos);
        if (ah.track < 0)
            return; // outside the strips: automation clicks do nothing
        auto_ = AutoGesture{};
        auto_.trackId = model_->project().tracks[ah.track].id;
        auto_.laneId = ah.strip.pseudo ? core::newId() : ah.strip.laneId;
        auto_.target = ah.strip.target;
        auto_.defaultValue = ah.strip.defaultValue;
        auto_.laneExisted = !ah.strip.pseudo;
        auto_.active = true;
        if (ah.onPoint) {
            core::AutomationPoint grabbed;
            model_->automationPoint(auto_.trackId, auto_.laneId, ah.t, &grabbed);
            auto_.press = grabbed;
            drag_ = Drag::AutomationMove;
        } else {
            auto_.press = core::AutomationPoint{ std::max<int64_t>(0, sampleAtX(pos.x())),
                                                 ah.value, QStringLiteral("linear") };
            drag_ = Drag::AutomationAdd;
        }
        auto_.preview = auto_.press;
        justAddedValid_ = false;
        viewport()->update();
        return;
    }
    if (h.clipId.isEmpty()) {
        marqueeAdditive_ = ev->modifiers() & Qt::ShiftModifier;
        if (!marqueeAdditive_)
            clearSelection();
        drag_ = Drag::Marquee;
        marquee_ = QRect(pos, pos);
        viewport()->update();
        return;
    }

    // Selection semantics.
    if (ev->modifiers() & Qt::ShiftModifier) {
        if (selection_.contains(h.clipId))
            selection_.removeAll(h.clipId);
        else
            selection_.append(h.clipId);
        emit selectionChanged(selection_);
    } else if (!selection_.contains(h.clipId)) {
        selection_ = { h.clipId };
        emit selectionChanged(selection_);
    }

    dragClip_ = h.clipId;
    origTrims_.clear();
    for (const auto& id : selection_)
        origTrims_.insert(id, model_->clipTrim(id));
    const Clip c = model_->clipCopy(h.clipId);
    origFade_ = (h.kind == Drag::FadeOut) ? c.fadeOut : c.fadeIn;

    if (tool_ == Tool::Fade)
        drag_ = pos.x() < h.rect.center().x() ? Drag::FadeIn : Drag::FadeOut;
    else if (h.kind == Drag::Move && (ev->modifiers() & Qt::AltModifier))
        drag_ = Drag::Slip;
    else
        drag_ = h.kind;
    viewport()->update();
}

void TimelineWidget::mouseMoveEvent(QMouseEvent* ev)
{
    const QPoint pos = ev->position().toPoint();
    if (drag_ == Drag::None) {
        applyHover(pos);
        return;
    }
    const double rate = model_->project().sampleRate;
    const int64_t delta = int64_t((pos.x() - pressPos_.x()) / pxPerSec_ * rate);
    const bool noSnap = ev->modifiers() & Qt::ControlModifier;

    switch (drag_) {
    case Drag::Scrub:
        emit seekRequested(sampleAtX(pos.x()));
        break;
    case Drag::Marquee:
        marquee_ = QRect(pressPos_, pos).normalized();
        viewport()->update();
        break;
    case Drag::Move: {
        preview_.clear();
        for (auto it = origTrims_.begin(); it != origTrims_.end(); ++it) {
            int64_t ns = std::max<int64_t>(0, it.value().timelineStart + delta);
            if (snap_ && !noSnap)
                ns = std::max<int64_t>(0, snapSample(ns, it.key()));
            preview_.insert(it.key(), ClipTrim{ it.value().sourceOffset, it.value().length, ns });
        }
        viewport()->update();
        break;
    }
    case Drag::TrimLeft: {
        const ClipTrim o = origTrims_.value(dragClip_);
        const int64_t end = o.timelineStart + o.length;
        const int64_t minStart = std::max<int64_t>(0, o.timelineStart - o.sourceOffset);
        int64_t ns = std::clamp<int64_t>(o.timelineStart + delta, minStart, end - 1);
        if (snap_ && !noSnap)
            ns = std::clamp<int64_t>(snapSample(ns, dragClip_), minStart, end - 1);
        preview_.insert(dragClip_, ClipTrim{ o.sourceOffset + (ns - o.timelineStart), end - ns, ns });
        viewport()->update();
        break;
    }
    case Drag::TrimRight: {
        const ClipTrim o = origTrims_.value(dragClip_);
        int64_t maxLen = o.length;
        if (const core::MediaItem* m = model_->project().mediaById(model_->clipCopy(dragClip_).mediaId))
            maxLen = m->frames - o.sourceOffset;
        int64_t nl = std::clamp<int64_t>(o.length + delta, 1, maxLen);
        if (snap_ && !noSnap) {
            const int64_t snappedEnd = snapSample(o.timelineStart + nl, dragClip_);
            nl = std::clamp<int64_t>(snappedEnd - o.timelineStart, 1, maxLen);
        }
        preview_.insert(dragClip_, ClipTrim{ o.sourceOffset, nl, o.timelineStart });
        viewport()->update();
        break;
    }
    case Drag::Slip: {
        const ClipTrim o = origTrims_.value(dragClip_);
        int64_t maxOff = o.sourceOffset;
        if (const core::MediaItem* m = model_->project().mediaById(model_->clipCopy(dragClip_).mediaId))
            maxOff = m->frames - o.length;
        const int64_t no = std::clamp<int64_t>(o.sourceOffset + delta, 0, std::max<int64_t>(0, maxOff));
        preview_.insert(dragClip_, ClipTrim{ no, o.length, o.timelineStart });
        viewport()->update();
        break;
    }
    case Drag::FadeIn:
    case Drag::FadeOut: {
        const bool in = drag_ == Drag::FadeIn;
        const int64_t nl = std::clamp<int64_t>(origFade_.length + (in ? delta : -delta), 0, origTrims_.value(dragClip_).length);
        previewFades_.insert(dragClip_ + (in ? QStringLiteral("|in") : QStringLiteral("|out")),
                             core::Fade{ nl, origFade_.curve, {} });
        viewport()->update();
        break;
    }
    case Drag::AutomationAdd:
    case Drag::AutomationMove: {
        // The gesture keeps its lane; t follows the cursor (snapped like every
        // other drag), value maps through the lane's range, clamped.
        int64_t t = std::max<int64_t>(0, sampleAtX(pos.x()));
        if (snap_ && !noSnap)
            t = std::max<int64_t>(0, snapSample(sampleAtX(pos.x()), QString()));
        AutoStrip strip;
        bool stripFound = false;
        const int ti = model_->trackIndex(auto_.trackId);
        if (ti >= 0)
            for (const AutoStrip& s : automationStrips(ti))
                if ((auto_.laneExisted && s.laneId == auto_.laneId) || (!auto_.laneExisted && s.pseudo)) {
                    strip = s;
                    stripFound = true;
                }
        if (!stripFound)
            break;
        auto_.preview.t = t;
        auto_.preview.value = yToValue(strip.rect, laneRange(auto_.target), pos.y());
        viewport()->update();
        break;
    }
    default:
        break;
    }
}

void TimelineWidget::mouseDoubleClickEvent(QMouseEvent* ev)
{
    if (ev->button() != Qt::LeftButton || tool_ != Tool::Automation)
        return;
    const AutoHit ah = autoHitTest(ev->position().toPoint());
    if (ah.track < 0 || !ah.onPoint)
        return;
    // The first click of this double-click may have just added this very
    // point (press on empty commits an add on release); don't undo it again.
    if (justAddedValid_ && justAddedT_ == ah.t && justAddedClock_.isValid()
        && justAddedClock_.elapsed() < QApplication::doubleClickInterval())
        return;
    const QString trackId = model_->project().tracks[ah.track].id;
    model_->push(new core::RemoveAutomationPointsCommand(model_, trackId, ah.strip.laneId,
                                                        QList<int64_t>{ ah.t }));
    viewport()->update();
}

void TimelineWidget::contextMenuEvent(QContextMenuEvent* ev)
{
    const QPoint pos = ev->pos();
    if (tool_ == Tool::Automation) {
        const AutoHit ah = autoHitTest(pos);
        if (ah.track >= 0 && ah.onPoint)
            showAutomationCurveMenu(ah, ev->globalPos());
        return;
    }
    const Hit h = hitTest(pos);
    if (h.kind == Drag::FadeIn || h.kind == Drag::FadeOut)
        showFadeCurveMenu(h, ev->globalPos());
}

void TimelineWidget::mouseReleaseEvent(QMouseEvent* ev)
{
    if (ev->button() != Qt::LeftButton || drag_ == Drag::None)
        return;
    commitDrag();
    drag_ = Drag::None;
    preview_.clear();
    previewFades_.clear();
    auto_.active = false;
    marquee_ = QRect();
    applyHover(ev->position().toPoint());
    viewport()->update();
}

void TimelineWidget::commitDrag()
{
    switch (drag_) {
    case Drag::Move: {
        if (preview_.isEmpty())
            break;
        bool changed = false;
        for (auto it = preview_.begin(); it != preview_.end(); ++it)
            if (!(it.value() == origTrims_.value(it.key())))
                changed = true;
        if (changed)
            model_->push(new core::MoveClipsCommand(model_, preview_));
        break;
    }
    case Drag::TrimLeft:
    case Drag::TrimRight: {
        const ClipTrim after = preview_.value(dragClip_);
        if (!(after == origTrims_.value(dragClip_)))
            model_->push(new core::TrimClipCommand(model_, dragClip_, after));
        break;
    }
    case Drag::Slip: {
        // Slip is a pure source-offset operation (P2 task 2): it goes through
        // SlipClipCommand so the clamping setClipTrim path can never touch
        // length or fades, and it merges as its own command kind.
        const ClipTrim after = preview_.value(dragClip_);
        if (after.sourceOffset != origTrims_.value(dragClip_).sourceOffset)
            model_->push(new core::SlipClipCommand(model_, dragClip_, after.sourceOffset));
        break;
    }
    case Drag::AutomationAdd: {
        if (!auto_.active)
            break;
        auto_.active = false;
        if (auto_.preview.t == auto_.press.t && auto_.preview.value == auto_.press.value) {
            model_->push(new core::AddAutomationPointCommand(model_, auto_.trackId, auto_.laneId,
                                                             auto_.target, auto_.defaultValue,
                                                             auto_.press));
        } else {
            // One gesture = one undo step: add at the press point, then the
            // drag, wrapped in a macro.
            auto& stack = model_->undoStack();
            stack.beginMacro(tr("Draw automation"));
            stack.push(new core::AddAutomationPointCommand(model_, auto_.trackId, auto_.laneId,
                                                           auto_.target, auto_.defaultValue,
                                                           auto_.press));
            stack.push(new core::MoveAutomationPointCommand(model_, auto_.trackId, auto_.laneId,
                                                            auto_.press.t, auto_.preview));
            stack.endMacro();
        }
        justAddedT_ = auto_.preview.t;
        justAddedClock_.start();
        justAddedValid_ = true;
        break;
    }
    case Drag::AutomationMove: {
        if (!auto_.active)
            break;
        auto_.active = false;
        if (auto_.preview.t != auto_.press.t || auto_.preview.value != auto_.press.value)
            model_->push(new core::MoveAutomationPointCommand(model_, auto_.trackId, auto_.laneId,
                                                              auto_.press.t, auto_.preview));
        break;
    }
    case Drag::FadeIn:
    case Drag::FadeOut: {
        const bool in = drag_ == Drag::FadeIn;
        const QString key = dragClip_ + (in ? QStringLiteral("|in") : QStringLiteral("|out"));
        if (previewFades_.contains(key))
            model_->push(new core::SetFadeCommand(model_, dragClip_, in, previewFades_.value(key)));
        break;
    }
    case Drag::Marquee: {
        if (marquee_.width() < 3 && marquee_.height() < 3)
            break;
        QStringList hits;
        const auto& proj = model_->project();
        for (int i = 0; i < proj.tracks.size(); ++i) {
            const int y = laneTop(i);
            if (y + trackH_ < marquee_.top() || y > marquee_.bottom())
                continue;
            for (const auto& c : proj.tracks[i].clips) {
                const int cx = xOfSample(c.timelineStart);
                const int cw = int(double(c.length) / proj.sampleRate * pxPerSec_);
                if (cx + cw >= marquee_.left() && cx <= marquee_.right())
                    hits.append(c.id);
            }
        }
        if (marqueeAdditive_) {
            for (const auto& id : hits)
                if (!selection_.contains(id))
                    selection_.append(id);
            emit selectionChanged(selection_);
        } else {
            selectClips(hits);
        }
        break;
    }
    default:
        break;
    }
}

void TimelineWidget::wheelEvent(QWheelEvent* ev)
{
    const QPoint pos = ev->position().toPoint();
    const int dy = ev->angleDelta().y();
    if (ev->modifiers() & Qt::ControlModifier) {
        setTrackHeight(trackH_ + (dy > 0 ? 8 : -8));
    } else if (ev->modifiers() & Qt::ShiftModifier) {
        horizontalScrollBar()->setValue(horizontalScrollBar()->value() - dy);
    } else {
        zoomAt(std::pow(1.15, -dy / 120.0), pos);
    }
    ev->accept();
}

void TimelineWidget::resizeEvent(QResizeEvent*)
{
    updateScrollbars();
}

void TimelineWidget::dragEnterEvent(QDragEnterEvent* ev)
{
    if (ev->mimeData()->hasUrls())
        ev->acceptProposedAction();
}

void TimelineWidget::dropEvent(QDropEvent* ev)
{
    QStringList paths;
    for (const auto& url : ev->mimeData()->urls())
        if (url.isLocalFile())
            paths.append(url.toLocalFile());
    if (!paths.isEmpty()) {
        emit filesDropped(paths);
        ev->acceptProposedAction();
    }
}

} // namespace ses::ui