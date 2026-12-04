#pragma once
// ExportDialog — offline bounce UI (ROADMAP P4 §4.10, DESIGN §4.7 / J6).
//
// Modal dialog: range (Whole / Loop / Selection, only when each exists and
// naming the real frames/sample range), WAV/FLAC + bit depth (MP3 is not
// offered — the note explains encoder availability), destination, and a
// worker-backed progress/cancel bar. Validation runs before any file is
// created; cancellation leaves no visible partial file; success offers
// Reveal file. The GUI thread stays responsive (the worker reports at 10 Hz)
// while the dialog is open.

#include "core/model/Project.h"
#include "engine/io/Export.h"

#include <QDialog>

#include <cstdint>

class QComboBox;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;

namespace ses::ui {

// One selectable export range, named with its real bounds before any file
// exists (ROADMAP §4.2/§4.3).
struct ExportRangeOption {
    QString label;   // "Whole project" | "Loop" | "Selection"
    QString display; // e.g. "00:01.500 – 00:03.000 (72,000 frames @ 48 kHz)"
    int64_t start = 0;
    int64_t frames = 0;
};

class ExportDialog : public QDialog {
    Q_OBJECT
public:
    ExportDialog(core::Project project, QVector<ExportRangeOption> ranges, int defaultBitDepth,
                 QWidget* parent = nullptr);

    bool runningExport() const { return running_; }
    QString exportedFile() const { return lastDestination_; }

protected:
    void closeEvent(QCloseEvent*) override;

private:
    void rebuildBitDepthOptions(bool keepSelection);
    void onFormatChanged(int index);
    void onStartPressed();
    void onProgress(const engine::ExportProgress& p);
    void onFinished(const engine::ExportResult& r);
    void setControlsEnabled(bool enabled);
    QString formatSampleRange(int64_t start, int64_t frames) const;

    core::Project project_;
    QVector<ExportRangeOption> ranges_;

    QComboBox* rangeBox_ = nullptr;
    QLabel* rangeLabel_ = nullptr;
    QComboBox* formatBox_ = nullptr;
    QComboBox* bitDepthBox_ = nullptr;
    QLabel* formatNote_ = nullptr;
    QLineEdit* destEdit_ = nullptr;
    QLabel* errorLabel_ = nullptr;
    QLabel* progressLabel_ = nullptr;
    QProgressBar* progressBar_ = nullptr;
    QPushButton* startButton_ = nullptr;
    QPushButton* revealButton_ = nullptr;
    QPushButton* closeButton_ = nullptr;

    engine::ExportWorker* worker_ = nullptr;
    bool running_ = false;
    QString lastDestination_;
    int lastBitDepth_ = 24;
    engine::ExportFormat lastFormat_ = engine::ExportFormat::Wav;
};

} // namespace ses::ui
