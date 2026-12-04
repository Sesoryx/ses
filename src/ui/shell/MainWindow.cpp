#include "ui/shell/MainWindow.h"

#include "core/commands/Commands.h"
#include "core/media/MediaProbe.h"
#include "core/persistence/SessionController.h"
#include "core/render/Automation.h"
#include "core/render/RenderPlanBuilder.h"
#include "ui/mixer/AbFader.h"
#include "ui/mixer/MixerPanel.h"
#include "ui/panels/AiPanel.h"
#include "ui/panels/HistoryPanel.h"
#include "ui/panels/ModelManagerPanel.h"
#include "ui/shell/DeviceRecovery.h"
#include "ui/shell/ExportDialog.h"
#include "ui/shell/Transport.h"
#include "ui/theme/Icons.h"
#include "ui/theme/Metrics.h"
#include "ui/theme/ThemeManager.h"
#include "ui/timeline/TimelineWidget.h"
#include "ui/timeline/TrackHeaders.h"
#include "ui/widgets/CheatSheet.h"
#include "ui/widgets/CoachMarks.h"
#include "ui/widgets/EmptyState.h"
#include "ui/widgets/Toast.h"

#include <QActionGroup>
#include <QApplication>
#include <QAbstractSpinBox>
#include <QCloseEvent>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFrame>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMenuBar>
#include <QMessageBox>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QSplitter>
#include <QStatusBar>
#include <QStyle>
#include <QTabWidget>
#include <QTextEdit>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <limits>

namespace ses::ui {

using core::SessionController;

namespace {

QString sha256File(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    while (!f.atEnd())
        hash.addData(f.read(65536));
    return QStringLiteral("sha256:") + QString::fromLatin1(hash.result().toHex());
}

QToolButton* toolButton(const QString& icon, const QString& tip, QWidget* parent)
{
    auto* b = new QToolButton(parent);
    b->setIcon(sesIcon(icon));
    b->setIconSize(QSize(18, 18));
    b->setToolTip(tip);
    b->setFocusPolicy(Qt::ClickFocus);
    return b;
}

QFrame* divider(QWidget* parent, int height)
{
    auto* line = new QFrame(parent);
    line->setObjectName(QStringLiteral("Divider"));
    line->setFixedWidth(1);
    line->setFixedHeight(height);
    return line;
}

} // namespace

MainWindow::MainWindow(QWidget* parent)
    : QMainWindow(parent)
    , decodePool_(&mediaCache_, model_.project().sampleRate, this, &decodeThreads_)
    , streamingPool_(&streamingCache_, model_.project().sampleRate, this, &decodeThreads_)
{
    setObjectName(QStringLiteral("MainWindow"));
    decodeThreads_.setMaxThreadCount(2); // DESIGN §3: two decode workers total
    resize(1280, 800);
    setMinimumSize(1000, 620);
    setAcceptDrops(true);

    settings_ = core::Settings::load();
    ThemeManager::instance()->setMode(ThemeManager::modeFromString(settings_.theme));

    // Real RT engine (P1 task 3): the default output device at the project
    // rate. If no device opens, Transport honestly stays in preview mode.
    engine_.open(model_.project().sampleRate);
    transport_ = new Transport(&model_, &engine_, this);
    recovery_ = new DeviceRecovery([this] { return reopenAudioDevice(); }, this);
    recovery_->setPlaybackActive([this] { return transport_->playing(); });
    toast_ = new Toast(this);

    auto* central = new QWidget(this);
    auto* vl = new QVBoxLayout(central);
    vl->setContentsMargins(0, 0, 0, 0);
    vl->setSpacing(0);
    setCentralWidget(central);

    buildTransportBar(central);

    // P3: persistent crash-recovery banner. Hidden unless load() found evidence
    // that the previous session ended without a clean shutdown.
    recoveryBar_ = new QFrame(central);
    recoveryBar_->setObjectName(QStringLiteral("RecoveryBar"));
    auto* rh = new QHBoxLayout(recoveryBar_);
    rh->setContentsMargins(metrics::space(4), metrics::space(2), metrics::space(4),
                           metrics::space(2));
    rh->setSpacing(metrics::space(2));
    recoveryLabel_ = new QLabel(recoveryBar_);
    recoveryLabel_->setProperty("role", QStringLiteral("secondary"));
    recoveryLabel_->setWordWrap(true);
    auto* restoreBtn = new QPushButton(QStringLiteral("Restore"), recoveryBar_);
    restoreBtn->setProperty("variant", QStringLiteral("primary"));
    restoreBtn->setFocusPolicy(Qt::ClickFocus);
    auto* dismissBtn = new QPushButton(QStringLiteral("Dismiss"), recoveryBar_);
    dismissBtn->setProperty("variant", QStringLiteral("ghost"));
    dismissBtn->setFocusPolicy(Qt::ClickFocus);
    connect(restoreBtn, &QPushButton::clicked, this, [this] {
        if (!session_ || editingLocked_)
            return;
        const core::RecoveryInfo info = session_->recovery();
        if (!info.autosaves.isEmpty()) {
            const core::LoadResult recovered = session_->loadAutosave(info.autosaves.first().path);
            if (recovered.status != core::PersistStatus::Ok) {
                toast_->show(recovered.error, true);
                return;
            }
            model_.push(new core::RestoreSnapshotCommand(&model_, model_.project(), recovered.project,
                                                         QStringLiteral("Restore autosave")));
        } else if (session_->journal().count() > 0) {
            session_->restoreEntry(session_->journal().count() - 1);
        } else {
            recoveryBar_->hide();
            return;
        }
        recoveryBar_->hide();
        toast_->show(QStringLiteral("Recovered the newest snapshot — Ctrl+Z to step back."));
    });
    connect(dismissBtn, &QPushButton::clicked, this, [this] { recoveryBar_->hide(); });
    rh->addWidget(recoveryLabel_, 1);
    rh->addWidget(restoreBtn);
    rh->addWidget(dismissBtn);
    recoveryBar_->hide();
    vl->addWidget(recoveryBar_);

    coach_ = new CoachMarks(&settings_, central);
    vl->addWidget(coach_);
    buildEditor(central);
    buildDock();
    buildStatusBar();
    buildActions();
    buildMenus();
    wireModel();

    qApp->installEventFilter(this);
    refreshTitle();
    refreshTransport();
    positionEmptyState();
    updateThemeIcon();

    // P2: retired render plans are freed on the GUI thread after the grace
    // window (DESIGN §4.3). 30 Hz is ample: the slot keeps at most a few
    // blocks of plans alive, and the app never blocks on this.
    planReclaimTimer_ = new QTimer(this);
    planReclaimTimer_->setInterval(33);
    connect(planReclaimTimer_, &QTimer::timeout, this, [this] { engine_.reclaimPlans(); });
    planReclaimTimer_->start();
}

// ---- transport bar ---------------------------------------------------------------

void MainWindow::buildTransportBar(QWidget* central)
{
    auto* bar = new QFrame(central);
    bar->setObjectName(QStringLiteral("TransportBar"));
    bar->setFixedHeight(60);
    auto* hl = new QHBoxLayout(bar);
    hl->setContentsMargins(metrics::space(4), metrics::space(2), metrics::space(4),
                           metrics::space(2));
    hl->setSpacing(metrics::space(2));

    auto* wordmark = new QLabel(QStringLiteral("ses"), bar);
    wordmark->setObjectName(QStringLiteral("Wordmark"));
    wordmark->setToolTip(QStringLiteral("ses — local-first audio workstation"));
    wordmark->setContentsMargins(0, 0, metrics::space(2), 0);

    playBtn_ = toolButton(QStringLiteral("play"), QStringLiteral("Play / stop (Space)"), bar);
    playBtn_->setIconSize(QSize(20, 20));
    playBtn_->setProperty("variant", QStringLiteral("transport"));
    playBtn_->setCheckable(true);
    connect(playBtn_, &QToolButton::toggled, this, [this](bool on) {
        on ? transport_->play() : transport_->stop();
    });
    auto* stopBtn = toolButton(QStringLiteral("stop"), QStringLiteral("Stop"), bar);
    stopBtn->setProperty("variant", QStringLiteral("transport"));
    connect(stopBtn, &QToolButton::clicked, transport_, &Transport::stop);
    auto* toStartBtn = toolButton(QStringLiteral("tostart"), QStringLiteral("To start (Enter)"), bar);
    toStartBtn->setProperty("variant", QStringLiteral("transport"));
    connect(toStartBtn, &QToolButton::clicked, transport_, &Transport::toStart);
    loopBtn_ = toolButton(QStringLiteral("loop"), QStringLiteral("Loop (L)"), bar);
    loopBtn_->setProperty("variant", QStringLiteral("transport"));
    loopBtn_->setCheckable(true);
    connect(loopBtn_, &QToolButton::toggled, transport_, &Transport::setLoop);

    auto* sep = divider(bar, 28);

    timeDisplay_ = new QLabel(QStringLiteral("00:00:00.000 / 00:00:00.000"), bar);
    timeDisplay_->setObjectName(QStringLiteral("TimeDisplay"));
    timeDisplay_->setMinimumWidth(210);

    abFader_ = new AbFader(bar);
    abFader_->setMinimumSize(280, 36);
    abFader_->setReducedMotion(settings_.reducedMotion);
    abFader_->setMode(model_.project().ab.mode);

    themeBtn_ = toolButton(QStringLiteral("moon"), QStringLiteral("Toggle theme (T)"), bar);
    connect(themeBtn_, &QToolButton::clicked, this, &MainWindow::toggleTheme);

    engineBadge_ = new QLabel(bar);
    engineBadge_->setObjectName(QStringLiteral("Badge"));
    engineBadge_->setText(transport_->previewMode()
                              ? QStringLiteral("Preview · no audio")
                              : QStringLiteral("CPU · engine"));
    engineBadge_->setToolTip(QStringLiteral("Audio engine: miniaudio device + RT mixer (P1). Without an output device the transport runs in labelled preview mode — no audio."));

    hl->addWidget(wordmark);
    hl->addWidget(playBtn_);
    hl->addWidget(stopBtn);
    hl->addWidget(toStartBtn);
    hl->addWidget(loopBtn_);
    hl->addWidget(sep);
    hl->addWidget(timeDisplay_);
    hl->addStretch(1);
    hl->addWidget(abFader_);
    hl->addSpacing(metrics::space(1));
    hl->addWidget(themeBtn_);
    hl->addWidget(engineBadge_);

    static_cast<QVBoxLayout*>(central->layout())->addWidget(bar);
}

// ---- editor ------------------------------------------------------------------------

void MainWindow::buildEditor(QWidget* central)
{
    mainSplit_ = new QSplitter(Qt::Horizontal, central);
    mainSplit_->setChildrenCollapsible(false);
    mainSplit_->setHandleWidth(1);
    editorSplit_ = new QSplitter(Qt::Vertical, mainSplit_);
    editorSplit_->setChildrenCollapsible(false);
    editorSplit_->setHandleWidth(1);

    auto* editorTop = new QWidget(editorSplit_);
    auto* ev = new QVBoxLayout(editorTop);
    ev->setContentsMargins(0, 0, 0, 0);
    ev->setSpacing(0);

    // Tool row.
    auto* toolRow = new QFrame(editorTop);
    toolRow->setObjectName(QStringLiteral("ToolRow"));
    auto* tl = new QHBoxLayout(toolRow);
    tl->setContentsMargins(metrics::space(3), metrics::space(1), metrics::space(3),
                           metrics::space(1));
    tl->setSpacing(metrics::space(1));

    toolGroup_ = new QActionGroup(this);
    toolGroup_->setExclusive(true);
    const struct ToolDef { const char* icon; const char* name; Tool tool; const char* key; } tools[] = {
        { "cursor", "Select (V)", Tool::Select, "V" },
        { "razor", "Razor (R)", Tool::Razor, "R" },
        { "fade", "Fade (F)", Tool::Fade, "F" },
        { "automation", "Automation (Shift+A) — editor lands in P4", Tool::Automation, "Shift+A" },
    };
    for (const auto& td : tools) {
        auto* act = new QAction(sesIcon(QLatin1String(td.icon)), QString::fromUtf8(td.name), this);
        act->setCheckable(true);
        act->setShortcut(QKeySequence(QLatin1String(td.key)));
        toolGroup_->addAction(act);
        addAction(act);
        auto* btn = new QToolButton(toolRow);
        btn->setDefaultAction(act);
        btn->setIconSize(QSize(18, 18));
        btn->setFocusPolicy(Qt::ClickFocus);
        tl->addWidget(btn);
        connect(act, &QAction::triggered, this, [this, t = td.tool] { timeline_->setTool(t); });
        if (td.tool == Tool::Select)
            act->setChecked(true);
    }

    tl->addWidget(divider(toolRow, 20));

    auto* magnet = new QAction(sesIcon(QStringLiteral("magnet")), QStringLiteral("Magnetic snap (hold Ctrl to bypass)"), this);
    magnet->setCheckable(true);
    magnet->setChecked(settings_.snap);
    addAction(magnet);
    auto* magnetBtn = new QToolButton(toolRow);
    magnetBtn->setDefaultAction(magnet);
    magnetBtn->setIconSize(QSize(18, 18));
    tl->addWidget(magnetBtn);
    connect(magnet, &QAction::toggled, this, [this](bool on) {
        timeline_->setSnap(on);
        settings_.snap = on;
        settings_.save();
    });

    auto* zoomOut = toolButton(QStringLiteral("minus"), QStringLiteral("Zoom out (−)"), toolRow);
    connect(zoomOut, &QToolButton::clicked, this, [this] { timeline_->zoomAt(0.8, QPoint(timeline_->viewport()->width() / 2, 0)); });
    auto* zoomIn = toolButton(QStringLiteral("plus"), QStringLiteral("Zoom in (+)"), toolRow);
    connect(zoomIn, &QToolButton::clicked, this, [this] { timeline_->zoomAt(1.25, QPoint(timeline_->viewport()->width() / 2, 0)); });
    auto* fit = toolButton(QStringLiteral("fit"), QStringLiteral("Zoom to fit (Ctrl+0)"), toolRow);
    connect(fit, &QToolButton::clicked, this, [this] { timeline_->zoomToFit(); });
    tl->addWidget(zoomOut);
    tl->addWidget(zoomIn);
    tl->addWidget(fit);
    tl->addStretch(1);

    selectionLabel_ = new QLabel(QStringLiteral("no selection"), toolRow);
    selectionLabel_->setProperty("role", QStringLiteral("secondary"));
    tl->addWidget(selectionLabel_);

    auto* mixerToggle = toolButton(QStringLiteral("sliders"), QStringLiteral("Show / hide mixer"), toolRow);
    mixerToggle->setCheckable(true);
    mixerToggle->setChecked(settings_.mixerVisible);
    connect(mixerToggle, &QToolButton::toggled, this, [this](bool on) {
        mixer_->setVisible(on);
        settings_.mixerVisible = on;
        settings_.save();
    });
    auto* dockToggle = toolButton(QStringLiteral("sparkles"), QStringLiteral("Show / hide dock"), toolRow);
    dockToggle->setCheckable(true);
    dockToggle->setChecked(settings_.dockVisible);
    connect(dockToggle, &QToolButton::toggled, this, [this](bool on) {
        dock_->setVisible(on);
        settings_.dockVisible = on;
        settings_.save();
    });
    tl->addWidget(mixerToggle);
    tl->addWidget(dockToggle);
    ev->addWidget(toolRow);

    // Headers + timeline.
    auto* content = new QWidget(editorTop);
    auto* ch = new QHBoxLayout(content);
    ch->setContentsMargins(0, 0, 0, 0);
    ch->setSpacing(0);
    headers_ = new TrackHeaders(&model_, content);
    timeline_ = new TimelineWidget(&model_, transport_, content);
    timeline_->setMinimumWidth(420);
    timeline_->setSnap(settings_.snap);
    timeline_->setMediaCache(&mediaCache_); // decoded peak LODs (P1 task 5)
    timeline_->setStreamingCache(&streamingCache_); // long-file scan peaks (P2 task 4)
    ch->addWidget(headers_);
    ch->addWidget(timeline_, 1);
    ev->addWidget(content, 1);

    empty_ = new EmptyState(timeline_->viewport());
    connect(empty_, &EmptyState::importRequested, this, [this] {
        const QString path = QFileDialog::getOpenFileName(this, QStringLiteral("Import audio"), QString(),
                                                          QStringLiteral("Audio (*.wav *.flac *.mp3 *.ogg *.oga);;All files (*)"));
        if (!path.isEmpty())
            importFiles({ path });
    });

    mixer_ = new MixerPanel(&model_, editorSplit_);
    mixer_->setVisible(settings_.mixerVisible);

    editorSplit_->addWidget(editorTop);
    editorSplit_->addWidget(mixer_);
    editorSplit_->setStretchFactor(0, 1);
    editorSplit_->setStretchFactor(1, 0);
    editorSplit_->setSizes({ 700, 224 });

    mainSplit_->addWidget(editorSplit_);
    mainSplit_->setStretchFactor(0, 1);
    static_cast<QVBoxLayout*>(central->layout())->addWidget(mainSplit_, 1);
}

void MainWindow::buildDock()
{
    dock_ = new QTabWidget(mainSplit_);
    ai_ = new AiPanel(&model_, dock_);
    history_ = new HistoryPanel(&model_, dock_);
    connect(history_, &HistoryPanel::restoreRequested, this, [this](int journalEntryIndex) {
        if (!session_)
            return;
        if (session_->restoreEntry(journalEntryIndex) < 0)
            toast_->show(QStringLiteral("That snapshot could not be restored (corrupt or missing object)."), true);
    });
    models_ = new ModelManagerPanel(dock_);
    dock_->addTab(ai_, sesIcon(QStringLiteral("sparkles")), QStringLiteral("AI"));
    dock_->addTab(history_, sesIcon(QStringLiteral("history")), QStringLiteral("History"));
    dock_->addTab(models_, sesIcon(QStringLiteral("cube")), QStringLiteral("Models"));
    dock_->setMinimumWidth(320);
    dock_->setVisible(settings_.dockVisible);
    mainSplit_->addWidget(dock_);
    mainSplit_->setStretchFactor(1, 0);
    mainSplit_->setSizes({ 940, 340 });
}

void MainWindow::buildStatusBar()
{
    statusBar()->setSizeGripEnabled(false);
    auto* offline = new QLabel(QStringLiteral("● Offline — local only"), this);
    offline->setObjectName(QStringLiteral("Badge"));
    offline->setProperty("status", QStringLiteral("ok"));
    offline->setToolTip(QStringLiteral("No telemetry, no cloud. The only network path is an explicit model download (P5)."));
    statusBar()->addWidget(offline);
    audioStatusLabel_ = new QLabel(this);
    audioStatusLabel_->setObjectName(QStringLiteral("Badge"));
    audioStatusLabel_->setToolTip(QStringLiteral("Output device state. Disconnected devices are reopened with bounded backoff; transport resumes after recovery."));
    statusBar()->addPermanentWidget(audioStatusLabel_);
    setAudioStatus(transport_->previewMode() ? QStringLiteral("Audio · preview only")
                                             : QStringLiteral("Audio · connected"),
                   transport_->previewMode() ? QStringLiteral("warn") : QStringLiteral("ok"));
    auto* sr = new QLabel(QStringLiteral("%1 kHz").arg(model_.project().sampleRate / 1000.0), this);
    sr->setToolTip(QStringLiteral("Project sample rate (fixed 48 kHz in v1)"));
    statusBar()->addPermanentWidget(sr);
    cursorLabel_ = new QLabel(QStringLiteral("00:00:00.000"), this);
    statusBar()->addPermanentWidget(cursorLabel_);
    // P4 slice 1 boundary surfaced (ROADMAP P4 Remaining): the RT mixer mixes
    // the first 32 tracks through the full graph; further tracks fall back to
    // the loose path (both buses, no track FX/routing). A persistent badge
    // names the fallback and updates in place (one fault = one notification,
    // §4.12); it disappears again when the count drops under the cap.
    mixerCapBadge_ = new QLabel(this);
    mixerCapBadge_->setObjectName(QStringLiteral("Badge"));
    mixerCapBadge_->setProperty("status", QStringLiteral("warn"));
    mixerCapBadge_->setToolTip(QStringLiteral(
        "The real-time mixer processes the first 32 tracks through the full "
        "graph (FX, A/B routing). Tracks beyond that still play through both "
        "buses without track FX or A/B routing."));
    mixerCapBadge_->hide();
    statusBar()->addPermanentWidget(mixerCapBadge_);
    // P4 remaining item (ROADMAP): automation lanes whose target the plan
    // builder cannot resolve are preserved in the project but never reach the
    // mixer (DESIGN §11.2). A persistent badge names them — one fault, one
    // notification, updated in place (§4.12).
    automationBadge_ = new QLabel(this);
    automationBadge_->setObjectName(QStringLiteral("Badge"));
    automationBadge_->setProperty("status", QStringLiteral("warn"));
    automationBadge_->setToolTip(QStringLiteral(
        "These automation lanes name a target this version cannot resolve. "
        "They are preserved in the project unchanged but do not affect the "
        "mix."));
    automationBadge_->hide();
    statusBar()->addPermanentWidget(automationBadge_);
}

// ---- actions / menus ------------------------------------------------------------------

void MainWindow::buildActions()
{
    const auto make = [this](const QString& text, const QKeySequence& seq, auto slot) {
        auto* act = new QAction(text, this);
        if (!seq.isEmpty())
            act->setShortcut(seq);
        connect(act, &QAction::triggered, this, slot);
        addAction(act);
        return act;
    };

    make(QStringLiteral("Import audio…"), QKeySequence(Qt::CTRL | Qt::Key_I), [this] {
        const QStringList paths = QFileDialog::getOpenFileNames(this, QStringLiteral("Import audio"), QString(),
                                                                QStringLiteral("Audio (*.wav *.flac *.mp3 *.ogg *.oga);;All files (*)"));
        if (!paths.isEmpty())
            importFiles(paths);
    });
    auto* openAct = make(QStringLiteral("Open project…"), QKeySequence(Qt::CTRL | Qt::Key_O), [this] { openProjectBundle(); });
    openAct->setToolTip(QStringLiteral("Open a .ego project bundle (atomic project.json + content-addressed journal)"));
    auto* saveAct = make(QStringLiteral("Save"), QKeySequence(Qt::CTRL | Qt::Key_S), [this] { saveProject(); });
    saveAct->setToolTip(QStringLiteral("Write project.json atomically (temp → fsync → rename)"));
    auto* saveAsAct = make(QStringLiteral("Save project as…"), QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_S),
                           [this] { saveProjectAs(); });
    saveAsAct->setToolTip(QStringLiteral("Copy this session into a new project bundle"));
    relinkAct_ = make(QStringLiteral("Relink missing media…"), QKeySequence(), [this] { relinkMissingMedia(); });
    relinkAct_->setToolTip(QStringLiteral("Find a missing file again — the pick must match its stored sha256"));
    retryAutosaveAct_ = make(QStringLiteral("Retry autosave"), QKeySequence(), [this] { retryAutosave(); });
    retryAutosaveAct_->setEnabled(false);
    retryAutosaveAct_->setToolTip(QStringLiteral("Clear the autosave suspension after an I/O failure"));
    auto* exportAct = make(QStringLiteral("Export…"), QKeySequence(Qt::CTRL | Qt::Key_E), [this] { openExport(); });
    exportAct->setToolTip(QStringLiteral("Offline bounce (WAV/FLAC, 48 kHz master, Selection/Loop/Whole project)"));
    make(QStringLiteral("Quit"), QKeySequence(Qt::CTRL | Qt::Key_Q), [this] { close(); });

    undoAct_ = make(QStringLiteral("Undo"), QKeySequence(Qt::CTRL | Qt::Key_Z), [this] { model_.undoStack().undo(); });
    redoAct_ = make(QStringLiteral("Redo"), QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_Z), [this] { model_.undoStack().redo(); });
    deleteAct_ = make(QStringLiteral("Remove clips"), QKeySequence(Qt::Key_Delete), [this] { removeSelection(); });
    make(QStringLiteral("Split at playhead"), QKeySequence(Qt::Key_S), [this] { splitAtPlayhead(); });
    make(QStringLiteral("Duplicate clips"), QKeySequence(Qt::CTRL | Qt::Key_D), [this] { duplicateSelection(); });
    make(QStringLiteral("Select all clips"), QKeySequence(Qt::CTRL | Qt::Key_A), [this] { timeline_->selectAll(); });

    make(QStringLiteral("Play / stop"), QKeySequence(Qt::Key_Space), [this] { transport_->toggle(); });
    auto* toStart = make(QStringLiteral("To start"), QKeySequence(Qt::Key_Return), [this] { transport_->toStart(); });
    toStart->setShortcuts({ QKeySequence(Qt::Key_Return), QKeySequence(Qt::Key_Enter) });
    make(QStringLiteral("Loop"), QKeySequence(Qt::Key_L), [this] { transport_->setLoop(!transport_->loop()); });
    make(QStringLiteral("Nudge back"), QKeySequence(Qt::Key_Comma), [this] { transport_->nudge(-model_.project().sampleRate); });
    make(QStringLiteral("Nudge forward"), QKeySequence(Qt::Key_Period), [this] { transport_->nudge(model_.project().sampleRate); });

    make(QStringLiteral("Solo A"), QKeySequence(Qt::Key_A), [this] { abFader_->setValue(0.0, true); });
    make(QStringLiteral("Solo B"), QKeySequence(Qt::Key_B), [this] { abFader_->setValue(1.0, true); });
    make(QStringLiteral("Toggle A/B"), QKeySequence(Qt::Key_Backslash), [this] {
        abFader_->setValue(abFader_->value() < 0.5 ? 1.0 : 0.0, true);
    });
    make(QStringLiteral("Route track to A"), QKeySequence(Qt::SHIFT | Qt::Key_1), [this] { routeSelectedTrack(QStringLiteral("A")); });
    make(QStringLiteral("Route track to B"), QKeySequence(Qt::SHIFT | Qt::Key_2), [this] { routeSelectedTrack(QStringLiteral("B")); });

    make(QStringLiteral("Mute track"), QKeySequence(Qt::Key_M), [this] { toggleSelectedTrackField(core::TrackField::Mute); });
    make(QStringLiteral("Solo track"), QKeySequence(Qt::SHIFT | Qt::Key_S), [this] { toggleSelectedTrackField(core::TrackField::Solo); });
    make(QStringLiteral("Add track"), QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_N), [this] {
        core::Track t;
        t.id = core::newId();
        t.name = QStringLiteral("Audio %1").arg(model_.project().tracks.size() + 1);
        model_.push(new core::AddTrackCommand(&model_, t));
    });

    auto* zin = make(QStringLiteral("Zoom in"), QKeySequence(Qt::Key_Plus), [this] { timeline_->zoomAt(1.25, QPoint(timeline_->viewport()->width() / 2, 0)); });
    zin->setShortcuts({ QKeySequence(Qt::Key_Plus), QKeySequence(Qt::Key_Equal) });
    make(QStringLiteral("Zoom out"), QKeySequence(Qt::Key_Minus), [this] { timeline_->zoomAt(0.8, QPoint(timeline_->viewport()->width() / 2, 0)); });
    make(QStringLiteral("Zoom to fit"), QKeySequence(Qt::CTRL | Qt::Key_0), [this] { timeline_->zoomToFit(); });
    make(QStringLiteral("Toggle theme"), QKeySequence(Qt::Key_T), [this] { toggleTheme(); });
    make(QStringLiteral("Next dock panel"), QKeySequence(Qt::CTRL | Qt::Key_Tab), [this] {
        dock_->setCurrentIndex((dock_->currentIndex() + 1) % dock_->count());
    });
    auto* cheat = make(QStringLiteral("Shortcut cheat sheet"), QKeySequence(Qt::Key_Question), [this] {
        CheatSheet dlg(this);
        dlg.exec();
    });
    cheat->setShortcuts({ QKeySequence(Qt::Key_Question), QKeySequence(Qt::Key_F1) });
    make(QStringLiteral("About ses"), QKeySequence(), [this] {
        QMessageBox::about(this, QStringLiteral("ses"),
                           QStringLiteral("<b>ses 0.1.0</b> — local-first audio workstation.<br><br>"
                                          "UI-first slice: editing shell, theme system, undo history.<br>"
                                          "Audio engine: miniaudio device + RT mixer (P1). Inference (P5) "
                                          "is not connected yet.<br><br>"
                                          "No cloud. No telemetry. Your audio stays on this machine."));
    });

    const auto refreshUndo = [this] {
        undoAct_->setEnabled(model_.undoStack().canUndo());
        redoAct_->setEnabled(model_.undoStack().canRedo());
        undoAct_->setText(model_.undoStack().canUndo()
                              ? QStringLiteral("Undo %1").arg(model_.undoStack().undoText())
                              : QStringLiteral("Undo"));
        redoAct_->setText(model_.undoStack().canRedo()
                              ? QStringLiteral("Redo %1").arg(model_.undoStack().redoText())
                              : QStringLiteral("Redo"));
    };
    connect(&model_.undoStack(), &QUndoStack::indexChanged, this, refreshUndo);
    refreshUndo();
}

void MainWindow::buildMenus()
{
    auto* file = menuBar()->addMenu(QStringLiteral("&File"));
    auto* edit = menuBar()->addMenu(QStringLiteral("&Edit"));
    auto* track = menuBar()->addMenu(QStringLiteral("&Track"));
    auto* transportMenu = menuBar()->addMenu(QStringLiteral("T&ransport"));
    auto* view = menuBar()->addMenu(QStringLiteral("&View"));
    auto* help = menuBar()->addMenu(QStringLiteral("&Help"));

    const auto acts = actions();
    const auto find = [&acts](const QString& text) -> QAction* {
        for (auto* a : acts)
            if (a->text() == text)
                return a;
        return nullptr;
    };
    const auto add = [](QMenu* m, QAction* a) { if (a) m->addAction(a); };

    add(file, find(QStringLiteral("Import audio…")));
    add(file, find(QStringLiteral("Open project…")));
    add(file, find(QStringLiteral("Save")));
    add(file, find(QStringLiteral("Save project as…")));
    add(file, find(QStringLiteral("Export…")));
    file->addSeparator();
    add(file, find(QStringLiteral("Quit")));

    add(edit, undoAct_);
    add(edit, redoAct_);
    edit->addSeparator();
    add(edit, find(QStringLiteral("Split at playhead")));
    add(edit, find(QStringLiteral("Duplicate clips")));
    add(edit, deleteAct_);
    add(edit, find(QStringLiteral("Select all clips")));

    add(track, find(QStringLiteral("Add track")));
    add(track, find(QStringLiteral("Mute track")));
    add(track, find(QStringLiteral("Solo track")));
    track->addSeparator();
    add(track, find(QStringLiteral("Route track to A")));
    add(track, find(QStringLiteral("Route track to B")));

    add(transportMenu, find(QStringLiteral("Play / stop")));
    add(transportMenu, find(QStringLiteral("To start")));
    add(transportMenu, find(QStringLiteral("Loop")));
    add(transportMenu, find(QStringLiteral("Nudge back")));
    add(transportMenu, find(QStringLiteral("Nudge forward")));
    transportMenu->addSeparator();
    add(transportMenu, find(QStringLiteral("Solo A")));
    add(transportMenu, find(QStringLiteral("Solo B")));
    add(transportMenu, find(QStringLiteral("Toggle A/B")));

    add(view, find(QStringLiteral("Zoom in")));
    add(view, find(QStringLiteral("Zoom out")));
    add(view, find(QStringLiteral("Zoom to fit")));
    view->addSeparator();
    add(view, find(QStringLiteral("Toggle theme")));
    add(view, find(QStringLiteral("Next dock panel")));

    add(help, find(QStringLiteral("Shortcut cheat sheet")));
    add(help, find(QStringLiteral("About ses")));
}

// ---- wiring ---------------------------------------------------------------------------

void MainWindow::wireModel()
{
    connect(&model_, &core::ProjectModel::changed, this, [this] {
        refreshTitle();
        refreshTransport();
        positionEmptyState();
        refreshMixerCapStatus();
        refreshAutomationStatus();
        publishRenderPlan();
        // Sync A/B fader + mode from the model (undo, bus commands) and push
        // them to the engine as RT parameter commands (P4).
        abFader_->blockSignals(true);
        abFader_->setValue(model_.project().ab.fader);
        abFader_->blockSignals(false);
        abFader_->setMode(model_.project().ab.mode);
        engine_.setAbFader(model_.project().ab.fader);
        engine_.setAbMode(model_.project().ab.mode == QLatin1String("split"));
    });
    connect(transport_, &Transport::playheadChanged, this, [this](int64_t) { refreshTransport(); });
    connect(transport_, &Transport::playingChanged, this, [this](bool on) {
        playBtn_->blockSignals(true);
        playBtn_->setChecked(on);
        playBtn_->blockSignals(false);
    });
    connect(transport_, &Transport::loopChanged, this, [this](bool on) {
        loopBtn_->blockSignals(true);
        loopBtn_->setChecked(on);
        loopBtn_->blockSignals(false);
    });

    // P1 task 4 + P4: the 30 Hz telemetry drain (Transport) feeds the master
    // and per-track meters (peak bar + RMS tick). Values are reduced off the
    // widget path; the panel only displays them.
    mixer_->setMeteringEnabled(!transport_->previewMode());
    connect(transport_, &Transport::telemetryUpdated, this,
            [this](const engine::Telemetry& t) {
                mixer_->setMasterLevels(t.masterPeak, t.masterRms);
                for (int i = 0; i < t.trackCount; ++i)
                    mixer_->setTrackLevels(i, t.trackPeak[i], t.trackRms[i]);
            });
    // P1 task 7: close/reopen on the GUI thread with bounded backoff. The
    // transport freezes (not silent preview) while the output is unavailable.
    connect(transport_, &Transport::deviceEvent, recovery_, &DeviceRecovery::handleEvent);
    connect(recovery_, &DeviceRecovery::interrupted, this, [this] {
        transport_->preserveEngineState();
        mixer_->setMeteringEnabled(false);
        engineBadge_->setText(QStringLiteral("Audio · reconnecting"));
        engineBadge_->setProperty("status", QStringLiteral("warn"));
        setAudioStatus(QStringLiteral("Audio · reconnecting"), QStringLiteral("warn"));
        toast_->show(QStringLiteral("Audio device disconnected — reconnecting…"), true);
    });
    connect(recovery_, &DeviceRecovery::attemptStarted, this,
            [this](int attempt, int maximum) {
                setAudioStatus(QStringLiteral("Audio · reconnecting %1/%2").arg(attempt).arg(maximum),
                               QStringLiteral("warn"));
            });
    connect(recovery_, &DeviceRecovery::retryScheduled, this,
            [this](int nextAttempt, int maximum, int delayMs) {
                const double seconds = delayMs / 1000.0;
                setAudioStatus(QStringLiteral("Audio · retry %1/%2 in %3 s")
                                   .arg(nextAttempt).arg(maximum)
                                   .arg(seconds, 0, 'f', delayMs % 1000 == 0 ? 0 : 1),
                               QStringLiteral("warn"));
            });
    connect(recovery_, &DeviceRecovery::recovered, this, [this] {
        engineBadge_->setText(QStringLiteral("CPU · engine"));
        engineBadge_->setProperty("status", QStringLiteral("ok"));
        setAudioStatus(QStringLiteral("Audio · connected"), QStringLiteral("ok"));
        mixer_->setMeteringEnabled(true);
        toast_->show(transport_->playing()
                         ? QStringLiteral("Audio device reconnected — playback resumed")
                         : QStringLiteral("Audio device reconnected"));
    });
    connect(recovery_, &DeviceRecovery::failed, this, [this] {
        transport_->usePreviewMode();
        mixer_->setMeteringEnabled(false);
        engineBadge_->setText(QStringLiteral("Preview · no audio"));
        engineBadge_->setProperty("status", QStringLiteral("danger"));
        setAudioStatus(QStringLiteral("Audio · unavailable"), QStringLiteral("danger"));
        toast_->show(QStringLiteral("Audio device unavailable — transport is in preview mode (no audio)"), true);
    });

    // P1 task 5: the decode pool fills the MediaCache off the GUI thread;
    // decoded arenas are pinned while the project is open (DESIGN §4.3) and
    // the timeline repaints with real waveforms once peaks land.
    connect(&decodePool_, &engine::DecodePool::ready, this, [this](const QString& path) {
        mediaCache_.pin(path);
        timeline_->viewport()->update();
        // A clip whose arena just landed becomes audible in the plan.
        publishRenderPlan();
    });
    connect(&decodePool_, &engine::DecodePool::failed, this,
            [this](const QString& path, const QString& error) {
                toast_->show(QStringLiteral("%1: %2").arg(QFileInfo(path).fileName(), error), true);
            });

    // P2 task 4: long-file prefetch — the ring is publishable immediately,
    // scan peaks refresh the timeline, failures are honest toasts.
    connect(&streamingPool_, &engine::StreamingPrefetchPool::ready, this,
            [this](const QString& path) {
                streamingCache_.pin(path);
                publishRenderPlan();
            });
    connect(&streamingPool_, &engine::StreamingPrefetchPool::peaksReady, this,
            [this](const QString&) { timeline_->viewport()->update(); });
    connect(&streamingPool_, &engine::StreamingPrefetchPool::failed, this,
            [this](const QString& path, const QString& error) {
                toast_->show(QStringLiteral("%1: %2").arg(QFileInfo(path).fileName(), error), true);
            });

    connect(timeline_, &TimelineWidget::selectionChanged, this, [this](const QStringList& ids) {
        ai_->setSelectionScope(ids);
        selectionLabel_->setText(ids.isEmpty() ? QStringLiteral("no selection")
                                               : QStringLiteral("%1 clip(s) selected").arg(ids.size()));
        deleteAct_->setEnabled(!ids.isEmpty());
    });
    deleteAct_->setEnabled(false);
    connect(timeline_, &TimelineWidget::seekRequested, transport_, &Transport::seek);
    connect(timeline_, &TimelineWidget::splitRequested, this, [this](const QString& id, int64_t s) {
        auto* cmd = new core::SplitClipsCommand(&model_, id, s);
        if (cmd->isValid())
            model_.push(cmd);
        else
            delete cmd;
    });
    connect(timeline_, &TimelineWidget::filesDropped, this, &MainWindow::importFiles);

    connect(headers_, &TrackHeaders::addTrackRequested, this, [this] {
        core::Track t;
        t.id = core::newId();
        t.name = QStringLiteral("Audio %1").arg(model_.project().tracks.size() + 1);
        model_.push(new core::AddTrackCommand(&model_, t));
    });
    connect(headers_, &TrackHeaders::renameRequested, this, [this](const QString& id) {
        const core::Track* t = model_.project().trackById(id);
        if (!t)
            return;
        bool ok = false;
        const QString name = QInputDialog::getText(this, QStringLiteral("Rename track"),
                                                   QStringLiteral("Track name:"), QLineEdit::Normal, t->name, &ok);
        if (ok && !name.isEmpty() && name != t->name)
            model_.push(new core::SetTrackParamCommand(&model_, id, core::TrackField::Name, name));
    });
    connect(headers_, &TrackHeaders::verticalWheel, this, [this](int dy) {
        timeline_->verticalScrollBar()->setValue(timeline_->verticalScrollBar()->value() - dy);
    });
    connect(timeline_->verticalScrollBar(), &QScrollBar::valueChanged, headers_, &TrackHeaders::syncVertical);
    connect(timeline_, &TimelineWidget::zoomChanged, this, [this](double) { positionEmptyState(); });

    connect(abFader_, &AbFader::valueChanged, this, [this](double v) {
        model_.push(new core::SetAbFaderCommand(&model_, v));
    });
    connect(abFader_, &AbFader::modeChanged, this, [this](const QString& m) {
        model_.push(new core::SetAbModeCommand(&model_, m));
    });
    connect(abFader_, &AbFader::busAction, this, [this](int kind) {
        model_.push(new core::AbBusCommand(&model_, static_cast<core::AbBusCommand::Kind>(kind)));
    });

    connect(ThemeManager::instance(), &ThemeManager::themeChanged, this, [this] { updateThemeIcon(); });

    // P3: a session that lost the project lock opens read-only. Revert any
    // command that slips through the UI so the on-disk project cannot diverge.
    connect(&model_, &core::ProjectModel::commandPushed, this, [this](quint64, const QString&) {
        if (!editingLocked_)
            return;
        toast_->show(QStringLiteral("Read-only: another session holds this project. The edit was reverted."), true);
        model_.undoStack().undo();
    });
}

// ---- helpers ---------------------------------------------------------------------------

QString MainWindow::timeString(int64_t samples) const
{
    const int64_t rate = model_.project().sampleRate;
    const int64_t ms = samples * 1000 / std::max<int64_t>(1, rate);
    const int64_t h = ms / 3600000;
    const int64_t m = (ms / 60000) % 60;
    const int64_t s = (ms / 1000) % 60;
    const int64_t mm = ms % 1000;
    if (h == 0) {
        return QStringLiteral("%1:%2.%3")
            .arg(ms / 60000, 2, 10, QLatin1Char('0'))
            .arg(s, 2, 10, QLatin1Char('0'))
            .arg(mm, 3, 10, QLatin1Char('0'));
    }
    return QStringLiteral("%1:%2:%3.%4")
        .arg(h, 2, 10, QLatin1Char('0'))
        .arg(m, 2, 10, QLatin1Char('0'))
        .arg(s, 2, 10, QLatin1Char('0'))
        .arg(mm, 3, 10, QLatin1Char('0'));
}

void MainWindow::refreshTransport()
{
    timeDisplay_->setText(QStringLiteral("%1 / %2")
                              .arg(timeString(transport_->playhead()), timeString(model_.project().duration())));
    cursorLabel_->setText(timeString(transport_->playhead()));
}

void MainWindow::refreshTitle()
{
    const bool dirty = !model_.undoStack().isClean();
    setWindowTitle(QStringLiteral("%1%2 — ses").arg(model_.project().name, dirty ? QStringLiteral(" ●") : QString()));
}

namespace {
constexpr int kEmptyStateWidth = 480;
constexpr int kEmptyStateHeight = 260;
} // namespace

void MainWindow::positionEmptyState()
{
    const bool empty = model_.project().clipCount() == 0;
    empty_->setVisible(empty);
    if (empty) {
        QWidget* vp = timeline_->viewport();
        // Clamp to the viewport so the card stays fully visible at any size.
        const int w = std::min(kEmptyStateWidth, vp->width());
        const int h = std::min(kEmptyStateHeight, vp->height());
        empty_->resize(w, h);
        empty_->move(std::max(0, (vp->width() - w) / 2),
                     std::max(0, (vp->height() - h) / 2));
        empty_->raise();
    }
}

void MainWindow::updateThemeIcon()
{
    themeBtn_->setIcon(sesIcon(ThemeManager::instance()->isDark() ? QStringLiteral("moon") : QStringLiteral("sun")));
}

bool MainWindow::reopenAudioDevice()
{
    // AudioDevice's destructor stops the old callback before a new device is
    // opened. Transport commands restore all persistent playback state.
    engine_.close();
    if (!engine_.open(model_.project().sampleRate))
        return false;

    engine_.setLoop(transport_->loop(), transport_->loopStart(), transport_->loopEnd());
    engine_.seek(transport_->playhead());
    engine_.setAbFader(model_.project().ab.fader);
    engine_.setAbMode(model_.project().ab.mode == QLatin1String("split"));
    if (transport_->playing()) {
        if (!engine_.start()) {
            engine_.close();
            return false;
        }
        engine_.play();
    }
    return true;
}

void MainWindow::setAudioStatus(const QString& text, const QString& status)
{
    audioStatusLabel_->setText(text);
    audioStatusLabel_->setProperty("status", status);
    for (QLabel* label : { audioStatusLabel_, engineBadge_ }) {
        label->style()->unpolish(label);
        label->style()->polish(label);
    }
}

void MainWindow::refreshMixerCapStatus()
{
    if (!mixerCapBadge_)
        return;
    const int overflow = model_.project().tracks.size() - MixerPanel::mixerTrackCap();
    if (overflow <= 0) {
        mixerCapBadge_->hide();
        return;
    }
    mixerCapBadge_->setText(QStringLiteral("Mixer cap · %1 track(s) beyond 32: both buses, no track FX")
                                .arg(overflow));
    mixerCapBadge_->show();
}

void MainWindow::refreshAutomationStatus()
{
    if (!automationBadge_)
        return;
    int unknown = 0;
    for (const core::Track& track : model_.project().tracks)
        for (const core::AutomationLane& lane : track.automation)
            if (!core::parseAutomationTarget(lane.target).known())
                ++unknown;
    if (unknown == 0) {
        automationBadge_->hide();
        return;
    }
    automationBadge_->setText(
        QStringLiteral("Automation · %1 unrecognized target(s): kept, not audible").arg(unknown));
    automationBadge_->show();
}

QString MainWindow::selectedTrackId() const
{
    const QStringList sel = timeline_->selectedClips();
    if (!sel.isEmpty()) {
        const QString tid = model_.trackIdOfClip(sel.first());
        if (!tid.isEmpty())
            return tid;
    }
    const auto& tracks = model_.project().tracks;
    return tracks.isEmpty() ? QString() : tracks.first().id;
}

void MainWindow::routeSelectedTrack(const QString& routing)
{
    const QString tid = selectedTrackId();
    if (!tid.isEmpty())
        model_.push(new core::SetAbRoutingCommand(&model_, tid, routing));
}

void MainWindow::toggleSelectedTrackField(core::TrackField f)
{
    const QString tid = selectedTrackId();
    const core::Track* t = model_.project().trackById(tid);
    if (!t)
        return;
    const bool cur = f == core::TrackField::Mute ? t->mute : t->solo;
    model_.push(new core::SetTrackParamCommand(&model_, tid, f, !cur));
}

void MainWindow::removeSelection()
{
    const QStringList sel = timeline_->selectedClips();
    if (sel.isEmpty())
        return;
    model_.push(new core::RemoveClipsCommand(&model_, sel));
    toast_->show(QStringLiteral("Removed %1 clip(s) — Ctrl+Z to undo").arg(sel.size()));
}

void MainWindow::duplicateSelection()
{
    const QStringList sel = timeline_->selectedClips();
    if (sel.isEmpty())
        return;
    auto* macro = new QUndoCommand(QStringLiteral("Duplicate clips"));
    for (const auto& id : sel) {
        const core::Track* t = nullptr;
        const core::Clip* c = model_.project().clipById(id, &t);
        if (!c || !t)
            continue;
        core::Clip copy = *c;
        copy.id = core::newId();
        copy.timelineStart = c->end();
        new core::AddClipCommand(&model_, t->id, copy, -1, macro);
    }
    model_.push(macro);
}

void MainWindow::splitAtPlayhead()
{
    const int64_t s = transport_->playhead();
    const QStringList sel = timeline_->selectedClips();
    if (sel.isEmpty()) {
        toast_->show(QStringLiteral("Select a clip first, then press S to split at the playhead."), true);
        return;
    }
    auto* macro = new QUndoCommand(QStringLiteral("Split clips"));
    int valid = 0;
    for (const auto& id : sel) {
        auto* cmd = new core::SplitClipsCommand(&model_, id, s, macro);
        if (cmd->isValid())
            ++valid;
    }
    if (valid == 0) {
        delete macro;
        toast_->show(QStringLiteral("Playhead is outside the selected clip(s)."), true);
        return;
    }
    if (valid == 1)
        macro->setText(QStringLiteral("Split clip"));
    model_.push(macro);
}

void MainWindow::openExport()
{
    const core::Project& p = model_.project();
    const int rate = p.sampleRate > 0 ? p.sampleRate : 48000;
    const auto fmtRange = [this, rate](int64_t start, int64_t frames) {
        return QStringLiteral("%1 – %2 (%L3 frames @ %4 kHz)")
            .arg(timeString(start))
            .arg(timeString(start + frames))
            .arg(frames)
            .arg(rate / 1000);
    };

    QVector<ExportRangeOption> ranges;
    {
        ExportRangeOption whole;
        whole.label = QStringLiteral("Whole project");
        whole.start = 0;
        whole.frames = p.duration();
        whole.display = fmtRange(whole.start, whole.frames);
        ranges.append(whole);
    }
    if (transport_->loop() && transport_->loopEnd() > transport_->loopStart()) {
        ExportRangeOption loop;
        loop.label = QStringLiteral("Loop");
        loop.start = transport_->loopStart();
        loop.frames = transport_->loopEnd() - transport_->loopStart();
        loop.display = fmtRange(loop.start, loop.frames);
        ranges.append(loop);
    }
    {
        int64_t selStart = INT64_MAX;
        int64_t selEnd = INT64_MIN;
        bool any = false;
        for (const QString& id : timeline_->selectedClips()) {
            const core::Clip* c = p.clipById(id);
            if (!c)
                continue;
            selStart = std::min(selStart, c->timelineStart);
            selEnd = std::max(selEnd, c->end());
            any = true;
        }
        if (any && selEnd > selStart) {
            ExportRangeOption sel;
            sel.label = QStringLiteral("Selection");
            sel.start = selStart;
            sel.frames = selEnd - selStart;
            sel.display = fmtRange(sel.start, sel.frames);
            ranges.append(sel);
        }
    }

    ExportDialog dlg(p, ranges, p.bitDepthExport, this);
    dlg.exec();
}

void MainWindow::publishRenderPlan()
{
    // GUI thread only. The builder reads the project + MediaCache (short
    // files) + StreamingCache (long files); the engine owns the plan
    // afterwards (the slot frees it after the grace window).
    core::RenderPlanBuilder builder(&mediaCache_, &streamingCache_);
    bool ok = true;
    auto* plan = new core::RenderPlan(builder.build(model_.project(), &ok));
    if (!ok) {
        // Invalid FX coefficients / unbuildable chain: keep the last valid
        // plan audible rather than applying a partial graph (ROADMAP §5.1).
        delete plan;
        toast_->show(QStringLiteral("An FX chain has invalid parameters \u2014 keeping the previous mix."), true);
        return;
    }
    engine_.publishPlan(plan);
}

void MainWindow::importFiles(const QStringList& paths)
{
    if (editingLocked_) {
        toast_->show(QStringLiteral("Read-only: another session holds this project lock."), true);
        return;
    }
    const bool firstImport = model_.project().clipCount() == 0;
    int imported = 0;
    for (const auto& path : paths) {
        const QFileInfo fi(path);
        // probeWav stays the WAV pre-check (ROADMAP §2.7); every other format
        // the decode pool handles imports through its metadata probe.
        int sampleRate = 0, channels = 0;
        int64_t frames = 0;
        QString error;
        const bool isWav = fi.suffix().compare(QStringLiteral("wav"), Qt::CaseInsensitive) == 0;
        if (isWav) {
            const core::MediaInfo info = core::probeWav(path);
            if (!info.ok) {
                toast_->show(QStringLiteral("%1: %2").arg(fi.fileName(), info.error), true);
                continue;
            }
            sampleRate = info.sampleRate;
            channels = info.channels;
            frames = info.frames;
        } else if (!engine::probeFile(path, sampleRate, channels, frames, error)) {
            toast_->show(QStringLiteral("%1: %2").arg(fi.fileName(), error), true);
            continue;
        }

        core::MediaItem m;
        m.id = core::newId();
        m.path = path;
        m.format = fi.suffix().toLower();
        m.sampleRate = sampleRate;
        m.channels = channels;
        m.frames = frames;
        m.contentHash = sha256File(path);

        // Copy-on-import by default (DESIGN §11.1): once a bundle is open the
        // bytes are hashed while copied into media/<sha256>.<ext> and published
        // atomically, so relink-by-hash is a directory scan. Without a bundle
        // the item keeps its external path + content hash (reference mode).
        if (session_ && session_->isOpen() && !session_->isReadOnly()) {
            const core::MediaImport imported = session_->store().copyMedia(path);
            if (!imported.ok) {
                toast_->show(QStringLiteral("%1: %2").arg(fi.fileName(), imported.error), true);
                continue;
            }
            // Keep the model path absolute (caches key on real files); the
            // store relativizes it against the bundle root on save.
            m.path = session_->store().resolveMediaPath(imported.storedPath);
            m.contentHash = imported.contentHash;
        }

        core::Clip c;
        c.id = core::newId();
        c.name = fi.completeBaseName();
        c.length = frames;
        c.timelineStart = model_.project().duration();

        model_.push(new core::ImportMediaCommand(&model_, m, c, selectedTrackId()));
        // P2 task 4: long files stream through the prefetch ring (no whole
        // PCM arena); short files keep the whole-decode path. The gate is
        // on projected project-rate frames so a 44.1 kHz file is judged by
        // what playback actually holds.
        const int64_t projectRate = model_.project().sampleRate;
        int64_t projectFrames = frames;
        if (sampleRate > 0 && frames > 0 && projectRate > 0) {
            projectFrames = frames > std::numeric_limits<int64_t>::max() / projectRate
                                ? std::numeric_limits<int64_t>::max()
                                : frames * projectRate / sampleRate;
        }
        if (engine::shouldStream(projectFrames)) {
            streamingPool_.request(path, projectFrames, model_.project().sampleRate);
        } else {
            decodePool_.request(path); // PCM + peak LODs land off-GUI (P1 task 5)
        }
        ++imported;
        if (sampleRate != model_.project().sampleRate)
            toast_->show(QStringLiteral("%1 is %2 Hz — decoded at the %3 Hz project rate")
                             .arg(fi.fileName())
                             .arg(sampleRate)
                             .arg(model_.project().sampleRate));
    }
    if (imported > 0) {
        toast_->show(QStringLiteral("Imported %1 file(s) — Ctrl+Z to undo").arg(imported));
        if (firstImport)
            timeline_->zoomToFit();
    }
}

void MainWindow::toggleTheme()
{
    applyThemeMode(ThemeManager::instance()->isDark() ? QStringLiteral("light") : QStringLiteral("dark"));
}

void MainWindow::applyThemeMode(const QString& mode)
{
    settings_.theme = mode;
    settings_.save();
    ThemeManager::instance()->setMode(ThemeManager::modeFromString(mode));
}

// ---- persistence (P3) ------------------------------------------------------------------

MainWindow::~MainWindow()
{
    if (history_)
        history_->setJournal(nullptr);
    if (session_) {
        session_->close();
        delete session_;
        session_ = nullptr;
    }
}

void MainWindow::openProjectBundle()
{
    if (!confirmSaveBeforeClose())
        return;

    const QString dir = QFileDialog::getExistingDirectory(this, QStringLiteral("Open ses project bundle"),
                                                          QString(), QFileDialog::ShowDirsOnly);
    if (dir.isEmpty())
        return;

    // Release the old bundle lock before touching the chosen one: reopening the
    // same bundle must not contend with ourselves.
    if (session_) {
        session_->close();
        delete session_;
        session_ = nullptr;
    }
    setEditingLocked(false);

    auto* session = new SessionController(dir, &model_, this);
    const core::LoadResult result = session->load();
    if (result.status != core::PersistStatus::Ok) {
        toast_->show(QStringLiteral("%1: %2").arg(QDir(dir).dirName(), result.error), true);
        delete session;
        return;
    }

    attachSession(session);
    handleRecoveryOffer();
    if (!result.missingMedia.isEmpty())
        toast_->show(QStringLiteral("%1 media file(s) are missing — unresolved clips are hatched and silent until relinked.")
                         .arg(result.missingMedia.size()),
                     true);
    timeline_->zoomToFit();
}

void MainWindow::saveProject()
{
    if (session_ == nullptr || !session_->isOpen()) {
        saveProjectAs();
        return;
    }
    QString error;
    if (session_->save(&error) != core::PersistStatus::Ok)
        toast_->show(error, true);
}

void MainWindow::saveProjectAs()
{
    const QString suggested = model_.project().name + QStringLiteral(".ego");
    QString path = QFileDialog::getSaveFileName(this, QStringLiteral("Save project as"), suggested,
                                                QStringLiteral("ses project (*.ego)"));
    if (path.isEmpty())
        return;
    if (!path.endsWith(QStringLiteral(".ego"), Qt::CaseInsensitive))
        path += QStringLiteral(".ego");
    if (QFileInfo(path).isDir()) {
        toast_->show(QStringLiteral("%1 is a directory").arg(path), true);
        return;
    }

    const core::Project copy = model_.project();
    if (session_) {
        session_->close();
        delete session_;
        session_ = nullptr;
    }
    auto* session = new SessionController(path, &model_, this);
    QString error;
    if (session->createFrom(copy, &error) != core::PersistStatus::Ok) {
        toast_->show(error, true);
        delete session;
        return;
    }
    attachSession(session);
    handleRecoveryOffer();
}

void MainWindow::attachSession(SessionController* session)
{
    session_ = session;
    connect(session, &SessionController::saved, this, [this](const QString& path) {
        toast_->show(QStringLiteral("Saved %1 — atomic write complete").arg(QFileInfo(path).fileName()));
    });
    connect(session, &SessionController::saveFailed, this,
            [this](const QString& reason) { toast_->show(reason, true); });
    connect(session, &SessionController::journalFailed, this,
            [this](const QString& reason) { toast_->show(reason, true); });
    connect(session, &SessionController::autosaveSuspended, this, [this](const QString& reason) {
        if (retryAutosaveAct_)
            retryAutosaveAct_->setEnabled(true);
        toast_->show(QStringLiteral("Autosave paused: %1 — File > Retry autosave resumes it.").arg(reason),
                     true);
    });
    connect(session, &SessionController::autosaveWritten, this, [this](const QString&) {
        if (retryAutosaveAct_)
            retryAutosaveAct_->setEnabled(false);
    });
    if (retryAutosaveAct_)
        retryAutosaveAct_->setEnabled(session->isAutosaveSuspended());
    connect(session, &SessionController::readOnlyChanged, this, &MainWindow::setEditingLocked);

    history_->setJournal(&session->journal());
    setEditingLocked(session->isReadOnly());
    if (session->isReadOnly() && !session->store().projectFile().isEmpty())
        toast_->show(QStringLiteral("Opened read-only: another session holds this project lock."), true);
    refreshTitle();
    publishRenderPlan();
}

void MainWindow::setEditingLocked(bool locked)
{
    if (editingLocked_ == locked)
        return;
    editingLocked_ = locked;
    if (relinkAct_)
        relinkAct_->setEnabled(!locked);
    refreshTitle();
    if (locked)
        statusBar()->showMessage(QStringLiteral("Read-only — another session holds this project lock."), 8000);
}

void MainWindow::handleRecoveryOffer()
{
    if (session_ == nullptr) {
        if (recoveryBar_)
            recoveryBar_->hide();
        return;
    }
    const core::RecoveryInfo info = session_->recovery();
    if (!info.crashDetected || editingLocked_) {
        if (recoveryBar_)
            recoveryBar_->hide();
        return;
    }
    QString text = QStringLiteral("The previous session ended unexpectedly.");
    if (!info.autosaves.isEmpty()) {
        const qint64 ts = info.autosaves.first().timestamp;
        text += QStringLiteral(" The newest autosave is from %1.")
                    .arg(QDateTime::fromMSecsSinceEpoch(ts).toString(QStringLiteral("HH:mm:ss")));
    } else {
        text += QStringLiteral(" A newer journal snapshot is available.");
    }
    recoveryLabel_->setText(text);
    recoveryBar_->show();
}

void MainWindow::relinkMissingMedia()
{
    if (session_ == nullptr || !session_->isOpen()) {
        toast_->show(QStringLiteral("Open a project bundle before relinking media."), true);
        return;
    }
    if (editingLocked_ || session_->isReadOnly()) {
        toast_->show(QStringLiteral("This bundle is read-only — release the lock before relinking."), true);
        return;
    }
    const QStringList missing = session_->store().missingMedia(model_.project());
    if (missing.isEmpty()) {
        toast_->show(QStringLiteral("No media is missing."));
        return;
    }
    const QString first = missing.first();
    const QString start = QFileInfo(session_->store().resolveMediaPath(first)).absolutePath();
    const QString file = QFileDialog::getOpenFileName(
        this, QStringLiteral("Relink %1").arg(QFileInfo(first).fileName()), start,
        QStringLiteral("Audio (*.wav *.flac *.mp3 *.ogg *.oga *.aif *.aiff);;All files (*)"));
    if (file.isEmpty())
        return;

    const core::MediaImport ref = session_->store().referenceMedia(file);
    if (!ref.ok) {
        toast_->show(ref.error, true);
        return;
    }
    QStringList ids;
    for (const auto& media : model_.project().mediaPool) {
        if (media.contentHash == ref.contentHash && missing.contains(media.path))
            ids.append(media.id);
    }
    if (ids.isEmpty()) {
        toast_->show(QStringLiteral("That file does not match any missing media by sha256 — nothing was relinked."), true);
        return;
    }
    auto* macro = new QUndoCommand(QStringLiteral("Relink media"));
    for (const QString& id : ids)
        new core::RelinkMediaCommand(&model_, id, ref.storedPath, QString(), macro);
    model_.push(macro);
    toast_->show(QStringLiteral("Relinked %1 file(s) by content hash.").arg(ids.size()));
}

void MainWindow::retryAutosave()
{
    if (session_ == nullptr || !session_->isOpen())
        return;
    session_->retryAutosave();
    if (retryAutosaveAct_)
        retryAutosaveAct_->setEnabled(session_->isAutosaveSuspended());
    if (!session_->isAutosaveSuspended())
        toast_->show(QStringLiteral("Autosave resumed."));
}

bool MainWindow::confirmSaveBeforeClose()
{
    if (model_.undoStack().isClean())
        return true;
    const auto choice = QMessageBox::warning(
        this, QStringLiteral("Unsaved changes"),
        QStringLiteral("Save changes to \"%1\" before closing?").arg(model_.project().name),
        QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel, QMessageBox::Save);
    if (choice == QMessageBox::Cancel)
        return false;
    if (choice == QMessageBox::Discard)
        return true;
    saveProject();
    return model_.undoStack().isClean();
}

// ---- events ---------------------------------------------------------------------------

bool MainWindow::eventFilter(QObject* obj, QEvent* ev)
{
    // Global shortcuts must not steal keys from text fields (§10.12).
    if (obj == qApp && ev->type() == QEvent::ShortcutOverride) {
        QWidget* fw = QApplication::focusWidget();
        if (fw && (qobject_cast<QLineEdit*>(fw) || qobject_cast<QTextEdit*>(fw)
                   || qobject_cast<QPlainTextEdit*>(fw) || qobject_cast<QAbstractSpinBox*>(fw))) {
            ev->accept();
            return true;
        }
    }
    if (timeline_ && obj == timeline_->viewport() && ev->type() == QEvent::Resize)
        positionEmptyState();
    return QMainWindow::eventFilter(obj, ev);
}

void MainWindow::dragEnterEvent(QDragEnterEvent* ev)
{
    if (ev->mimeData()->hasUrls())
        ev->acceptProposedAction();
}

void MainWindow::dropEvent(QDropEvent* ev)
{
    QStringList paths;
    for (const auto& url : ev->mimeData()->urls())
        if (url.isLocalFile())
            paths.append(url.toLocalFile());
    if (!paths.isEmpty()) {
        importFiles(paths);
        ev->acceptProposedAction();
    }
}

void MainWindow::closeEvent(QCloseEvent* ev)
{
    if (!confirmSaveBeforeClose()) {
        ev->ignore();
        return;
    }
    if (session_)
        session_->close(); // flush journal + write the clean-shutdown marker
    recovery_->cancel();
    streamingPool_.waitForDone();
    engine_.close();
    settings_.save();
    ev->accept();
}

void MainWindow::resizeEvent(QResizeEvent* ev)
{
    QMainWindow::resizeEvent(ev);
    positionEmptyState();
}

} // namespace ses::ui