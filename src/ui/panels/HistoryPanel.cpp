#include "ui/panels/HistoryPanel.h"

#include "core/persistence/SnapshotJournal.h"
#include "ui/theme/Icons.h"
#include "ui/theme/Metrics.h"

#include <QDateTime>
#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QMessageBox>
#include <QToolButton>
#include <QUndoView>
#include <QVBoxLayout>

namespace ses::ui {

HistoryPanel::HistoryPanel(core::ProjectModel* model, QWidget* parent)
    : QWidget(parent)
{
    auto* vl = new QVBoxLayout(this);
    vl->setContentsMargins(metrics::space(4), metrics::space(4), metrics::space(4),
                           metrics::space(4));
    vl->setSpacing(metrics::space(3));

    auto* bar = new QHBoxLayout;
    bar->setSpacing(metrics::space(2));
    auto* undo = new QToolButton(this);
    undo->setIcon(sesIcon(QStringLiteral("undo")));
    undo->setIconSize(QSize(18, 18));
    undo->setToolTip(QStringLiteral("Undo (Ctrl+Z)"));
    connect(undo, &QToolButton::clicked, &model->undoStack(), &QUndoStack::undo);
    auto* redo = new QToolButton(this);
    redo->setIcon(sesIcon(QStringLiteral("redo")));
    redo->setIconSize(QSize(18, 18));
    redo->setToolTip(QStringLiteral("Redo (Ctrl+Shift+Z)"));
    connect(redo, &QToolButton::clicked, &model->undoStack(), &QUndoStack::redo);
    auto* clear = new QToolButton(this);
    clear->setIcon(sesIcon(QStringLiteral("close")));
    clear->setIconSize(QSize(16, 16));
    clear->setToolTip(QStringLiteral("Clear history (guarded)"));
    connect(clear, &QToolButton::clicked, this, [this, model] {
        if (QMessageBox::question(this, QStringLiteral("Clear history"),
                                  QStringLiteral("Clear the undo history? Your audio stays as it is; only the ability to step back is removed."),
                                  QMessageBox::Yes | QMessageBox::No) == QMessageBox::Yes)
            model->undoStack().clear();
    });
    auto* title = new QLabel(QStringLiteral("History"), this);
    title->setProperty("role", QStringLiteral("title"));
    bar->addWidget(title);
    bar->addStretch(1);
    bar->addWidget(undo);
    bar->addWidget(redo);
    bar->addWidget(clear);
    vl->addLayout(bar);

    auto* view = new QUndoView(&model->undoStack(), this);
    view->setEmptyLabel(QStringLiteral("No edits yet — every change lands here."));
    view->setAlternatingRowColors(true);
    vl->addWidget(view, 1);

    auto* snapTitle = new QLabel(QStringLiteral("Snapshots"), this);
    snapTitle->setProperty("role", QStringLiteral("title"));
    vl->addWidget(snapTitle);

    snapshots_ = new QListWidget(this);
    snapshots_->setAlternatingRowColors(true);
    snapshots_->setMaximumHeight(180);
    snapshots_->setToolTip(QStringLiteral("Content-addressed journal. Double-click a snapshot to restore it as one undoable step."));
    connect(snapshots_, &QListWidget::itemActivated, this, [this](QListWidgetItem* item) {
        if (item == nullptr || journal_ == nullptr)
            return;
        const int index = item->data(Qt::UserRole).toInt();
        if (index >= 0)
            emit restoreRequested(index);
    });
    vl->addWidget(snapshots_);

    note_ = new QLabel(QStringLiteral("Open a project bundle to collect snapshots. Restoring is undoable."), this);
    note_->setProperty("role", QStringLiteral("secondary"));
    note_->setWordWrap(true);
    vl->addWidget(note_);

    const auto refresh = [undo, redo, model] {
        undo->setEnabled(model->undoStack().canUndo());
        redo->setEnabled(model->undoStack().canRedo());
    };
    connect(&model->undoStack(), &QUndoStack::indexChanged, this, refresh);
    refresh();
    rebuildSnapshots();
}

void HistoryPanel::setJournal(core::SnapshotJournal* journal)
{
    if (journal_ == journal) {
        rebuildSnapshots();
        return;
    }
    if (journal_ != nullptr) {
        disconnect(journal_, nullptr, this, nullptr);
    }
    journal_ = journal;
    if (journal_ != nullptr) {
        connect(journal_, &core::SnapshotJournal::appended, this, [this] { rebuildSnapshots(); });
        connect(journal_, &core::SnapshotJournal::cursorChanged, this, [this] { rebuildSnapshots(); });
        connect(journal_, &core::SnapshotJournal::failed, this,
                [this](const QString& reason) { note_->setText(reason); });
    }
    rebuildSnapshots();
}

void HistoryPanel::rebuildSnapshots()
{
    if (snapshots_ == nullptr)
        return;
    snapshots_->clear();
    if (journal_ == nullptr || journal_->count() == 0) {
        note_->setText(QStringLiteral("No snapshots yet — every committed edit lands here once a bundle is open."));
        return;
    }

    const auto& entries = journal_->entries();
    for (int i = int(entries.size()) - 1; i >= 0; --i) {
        const core::JournalEntry& e = entries[i];
        const QString when = QDateTime::fromMSecsSinceEpoch(e.timestamp).toString(QStringLiteral("HH:mm:ss"));
        const QString cursorMark = (i == journal_->cursor()) ? QStringLiteral("▶ ") : QStringLiteral("   ");
        const QString size = e.rawSize > 0 ? QStringLiteral("%1 KiB").arg(e.rawSize / 1024) : QStringLiteral("? KiB");
        auto* item = new QListWidgetItem(QStringLiteral("%1%2  %3  ·  %4").arg(cursorMark, when, e.label, size), snapshots_);
        item->setData(Qt::UserRole, i);
        item->setToolTip(e.hash);
    }
    note_->setText(QStringLiteral("Double-click a snapshot to restore it — the jump is one undo step and history is kept."));
}

} // namespace ses::ui
