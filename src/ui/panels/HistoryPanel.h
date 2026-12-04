#pragma once
// History panel (§10.6) — undo/redo timeline plus the persistent snapshot
// journal. Every committed command appends one snapshot; double-clicking an
// entry restores it as a RestoreSnapshotCommand, so a history jump is a single
// undo step and never deletes history.

#include "core/model/ProjectModel.h"

#include <QWidget>

class QLabel;
class QListWidget;

namespace ses::core {
class SnapshotJournal;
}

namespace ses::ui {

class HistoryPanel : public QWidget {
    Q_OBJECT
public:
    explicit HistoryPanel(core::ProjectModel* model, QWidget* parent = nullptr);

    // The session controller owns the journal; the panel only observes it.
    void setJournal(core::SnapshotJournal* journal);

signals:
    void restoreRequested(int journalEntryIndex);

private:
    void rebuildSnapshots();

    core::SnapshotJournal* journal_ = nullptr;
    QListWidget* snapshots_ = nullptr;
    QLabel* note_ = nullptr;
};

} // namespace ses::ui
