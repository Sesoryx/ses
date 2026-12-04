#pragma once
// TimelineWidget — custom QPainter NLE surface (DESIGN.md §10.9/§10.3).
// Not QGraphicsView, not QML: sample-accurate zoom, virtualized drawing,
// waveform LOD blitting, full hit-test control. Every gesture commits one
// undoable command on release (drag coalescing).

#include "core/media/MediaCache.h"
#include "core/media/StreamingCache.h"
#include "core/model/ProjectModel.h"
#include "ui/shell/Transport.h"

#include <QAbstractScrollArea>
#include <QElapsedTimer>
#include <QHash>
#include <QMap>
#include <QPair>
#include <QRect>

namespace ses::ui {

enum class Tool { Select, Razor, Fade, Automation };

class TimelineWidget : public QAbstractScrollArea {
    Q_OBJECT
public:
    static constexpr int kRulerHeight = 30;

    TimelineWidget(core::ProjectModel* model, Transport* transport, QWidget* parent = nullptr);

    Tool tool() const { return tool_; }
    void setTool(Tool t);

    double zoom() const { return pxPerSec_; }
    void setZoom(double pxPerSec); // anchored at viewport center
    void zoomAt(double factor, QPoint viewportPos);
    void zoomToFit();

    int trackHeight() const { return trackH_; }
    void setTrackHeight(int h);

    bool snap() const { return snap_; }
    void setSnap(bool on) { snap_ = on; }

    QStringList selectedClips() const { return selection_; }
    void selectClips(const QStringList& ids);
    void clearSelection();
    void selectAll();

    // Waveform source: decoded peak LODs in the GUI-side MediaCache (P1 task
    // 5) or, for long files, the StreamingCache scan peaks (P2 task 4).
    // Without a cache the timeline honestly draws no waveforms.
    void setMediaCache(core::MediaCache* cache) { mediaCache_ = cache; }
    void setStreamingCache(core::StreamingCache* cache) { streamingCache_ = cache; }

    int64_t sampleAtX(int viewportX) const;
    int xOfSample(int64_t sample) const;
    int laneTop(int trackIndex) const;

signals:
    void selectionChanged(const QStringList& clipIds);
    void seekRequested(int64_t sample);
    void splitRequested(const QString& clipId, int64_t sample);
    void filesDropped(const QStringList& paths);
    void zoomChanged(double pxPerSec);

protected:
    void paintEvent(QPaintEvent*) override;
    void mousePressEvent(QMouseEvent*) override;
    void mouseMoveEvent(QMouseEvent*) override;
    void mouseReleaseEvent(QMouseEvent*) override;
    void mouseDoubleClickEvent(QMouseEvent*) override;
    void contextMenuEvent(QContextMenuEvent*) override;
    void wheelEvent(QWheelEvent*) override;
    void resizeEvent(QResizeEvent*) override;
    void dragEnterEvent(QDragEnterEvent*) override;
    void dropEvent(QDropEvent*) override;

private:
    enum class Drag { None, Move, TrimLeft, TrimRight, Slip, FadeIn, FadeOut, Scrub, Marquee,
                      AutomationAdd, AutomationMove };
    struct Hit {
        Drag kind = Drag::None;
        QString clipId;
        int track = -1;
        QRectF rect;
    };

    // One automation strip: the 16 px band at the bottom of a track lane that
    // carries one AutomationLane's polyline (or the "create lane" strip when
    // the track has none). Viewport coordinates.
    struct AutoStrip {
        QRect rect;
        QString laneId; // empty for the pseudo (create-lane) strip
        QString target;
        double defaultValue = 1.0;
        bool pseudo = false;
    };
    struct AutoHit {
        int track = -1;
        AutoStrip strip;
        bool onPoint = false;
        int64_t t = 0; // automation point under the cursor (onPoint)
        double value = 0.0;
    };

    void updateScrollbars();
    void drawRuler(QPainter& p);
    void drawClip(QPainter& p, const core::Track& track, const core::Clip& clip, int laneY);
    void drawAutomation(QPainter& p);
    bool mediaFileExists(const QString& path) const;
    Hit hitTest(const QPoint& pos) const;
    int trackAtY(int y) const;
    double niceStepSec() const;
    int64_t snapSample(int64_t sample, const QString& excludeClip) const;
    QVector<AutoStrip> automationStrips(int trackIndex) const;
    AutoHit autoHitTest(const QPoint& pos) const;
    static QPair<double, double> laneRange(const QString& target);
    static int valueToY(const QRect& strip, const QPair<double, double>& range, double v);
    static double yToValue(const QRect& strip, const QPair<double, double>& range, int y);
    void applyHover(const QPoint& pos);
    void commitDrag();
    void showFadeCurveMenu(const Hit& h, const QPoint& globalPos);
    void showAutomationCurveMenu(const AutoHit& h, const QPoint& globalPos);
    QString timeLabel(double sec) const;

    core::ProjectModel* model_;
    Transport* transport_;
    Tool tool_ = Tool::Select;
    double pxPerSec_ = 100.0;
    int trackH_ = 84;
    bool snap_ = true;
    QStringList selection_;

    Drag drag_ = Drag::None;
    QString dragClip_;
    QPoint pressPos_;
    QMap<QString, core::ClipTrim> origTrims_;
    core::Fade origFade_;
    QMap<QString, core::ClipTrim> preview_;
    QMap<QString, core::Fade> previewFades_; // key: clipId + "|in" / "|out"
    QRect marquee_;
    bool marqueeAdditive_ = false;

    QString hoverClip_;
    Drag hoverKind_ = Drag::None;
    core::MediaCache* mediaCache_ = nullptr; // decoded peak LODs (not owned)
    core::StreamingCache* streamingCache_ = nullptr; // long-file peaks (not owned)
    // Existence cache for missing-media placeholders, cleared on every model
    // change so a relink or an external copy shows up on the next repaint.
    mutable QHash<QString, bool> existsCache_;

    // Automation gesture (P2 task 3): one pending add or one point drag, all
    // through the command catalog (Add/Move/RemoveAutomationPoint*).
    struct AutoGesture {
        QString trackId, laneId, target;
        double defaultValue = 1.0;
        core::AutomationPoint press; // point at press (add anchor / move origin)
        core::AutomationPoint preview; // live position while dragging
        bool laneExisted = false;
        bool active = false;
    } auto_;
    // Double-click on a point just added by the first click of this sequence
    // must not delete it again.
    int64_t justAddedT_ = -1;
    QElapsedTimer justAddedClock_;
    bool justAddedValid_ = false;
};

} // namespace ses::ui