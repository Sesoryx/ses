// ExportDialog implementation (ROADMAP P4). See the header for the contract.

#include "ui/shell/ExportDialog.h"

#include "ui/theme/Metrics.h"

#include <QCloseEvent>
#include <QComboBox>
#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QStandardPaths>
#include <QUrl>
#include <QVBoxLayout>

namespace ses::ui {

namespace {

QString sanitizeFileName(const QString& name)
{
    QString out = name.trimmed();
    for (QChar c : out)
        if (c == QLatin1Char('/') || c == QLatin1Char('\\') || c == QLatin1Char(':')
            || c == QLatin1Char('*') || c == QLatin1Char('?') || c == QLatin1Char('"')
            || c == QLatin1Char('<') || c == QLatin1Char('>') || c == QLatin1Char('|'))
            c = QLatin1Char('_');
    if (out.isEmpty() || out == QStringLiteral("Untitled"))
        out = QStringLiteral("export");
    return out;
}

QString formatTime(int64_t samples, int sampleRate)
{
    const int64_t ms = samples * 1000 / std::max<int64_t>(1, sampleRate);
    const int64_t h = ms / 3600000;
    const int64_t m = (ms / 60000) % 60;
    const int64_t s = (ms / 1000) % 60;
    const int64_t milli = ms % 1000;
    if (h == 0)
        return QStringLiteral("%1:%2.%3")
            .arg(ms / 60000, 2, 10, QLatin1Char('0'))
            .arg(s, 2, 10, QLatin1Char('0'))
            .arg(milli, 3, 10, QLatin1Char('0'));
    return QStringLiteral("%1:%2:%3.%4")
        .arg(h, 2, 10, QLatin1Char('0'))
        .arg(m, 2, 10, QLatin1Char('0'))
        .arg(s, 2, 10, QLatin1Char('0'))
        .arg(milli, 3, 10, QLatin1Char('0'));
}

QString ensureExtension(const QString& path, const QString& ext)
{
    const QFileInfo fi(path);
    if (fi.suffix().compare(ext, Qt::CaseInsensitive) == 0)
        return path;
    // Keep the name, swap/append the container extension so the file content
    // (WAV vs FLAC) always matches the name.
    const QString base = fi.path().isEmpty()
                             ? fi.completeBaseName() + QLatin1Char('.') + ext
                             : fi.absolutePath() + QLatin1Char('/') + fi.completeBaseName()
                                   + QLatin1Char('.') + ext;
    return base;
}

} // namespace

ExportDialog::ExportDialog(core::Project project, QVector<ExportRangeOption> ranges,
                           int defaultBitDepth, QWidget* parent)
    : QDialog(parent)
    , project_(std::move(project))
    , ranges_(std::move(ranges))
    , lastBitDepth_(defaultBitDepth)
{
    setWindowTitle(QStringLiteral("Export"));
    setModal(true);
    auto* vl = new QVBoxLayout(this);
    vl->setContentsMargins(metrics::space(5), metrics::space(5), metrics::space(5),
                           metrics::space(5));
    vl->setSpacing(metrics::space(4));

    // --- Range ---
    auto* rangeGroup = new QGroupBox(QStringLiteral("Range"), this);
    auto* rangeLayout = new QVBoxLayout(rangeGroup);
    rangeLayout->setContentsMargins(metrics::space(3), metrics::space(4), metrics::space(3),
                                    metrics::space(3));
    rangeLayout->setSpacing(metrics::space(2));
    rangeBox_ = new QComboBox(rangeGroup);
    for (const ExportRangeOption& r : ranges_)
        rangeBox_->addItem(r.label);
    rangeLabel_ = new QLabel(rangeGroup);
    rangeLabel_->setWordWrap(true);
    rangeLabel_->setProperty("role", QStringLiteral("secondary"));
    rangeLayout->addWidget(rangeBox_);
    rangeLayout->addWidget(rangeLabel_);
    vl->addWidget(rangeGroup);
    connect(rangeBox_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int i) {
                if (i >= 0 && i < ranges_.size())
                    rangeLabel_->setText(ranges_[i].display);
            });
    if (!ranges_.isEmpty())
        rangeLabel_->setText(ranges_.first().display);

    // --- Format ---
    auto* formatGroup = new QGroupBox(QStringLiteral("Format"), this);
    auto* formatLayout = new QVBoxLayout(formatGroup);
    formatLayout->setContentsMargins(metrics::space(3), metrics::space(4), metrics::space(3),
                                     metrics::space(3));
    formatLayout->setSpacing(metrics::space(2));
    formatBox_ = new QComboBox(formatGroup);
    formatBox_->addItem(QStringLiteral("WAV"));
    formatBox_->addItem(QStringLiteral("FLAC"));
    bitDepthBox_ = new QComboBox(formatGroup);
    formatNote_ = new QLabel(formatGroup);
    formatNote_->setWordWrap(true);
    formatNote_->setProperty("role", QStringLiteral("secondary"));
    formatLayout->addWidget(formatBox_);
    formatLayout->addWidget(bitDepthBox_);
    formatLayout->addWidget(formatNote_);
    vl->addWidget(formatGroup);
    connect(formatBox_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &ExportDialog::onFormatChanged);
    rebuildBitDepthOptions(false);

    // --- Destination ---
    auto* destGroup = new QGroupBox(QStringLiteral("Destination"), this);
    auto* destLayout = new QHBoxLayout(destGroup);
    destLayout->setContentsMargins(metrics::space(3), metrics::space(4), metrics::space(3),
                                   metrics::space(3));
    destLayout->setSpacing(metrics::space(2));
    destEdit_ = new QLineEdit(destGroup);
    destEdit_->setPlaceholderText(QStringLiteral("Choose a destination file"));
    auto* browseButton = new QPushButton(QStringLiteral("Browse…"), destGroup);
    destLayout->addWidget(destEdit_, 1);
    destLayout->addWidget(browseButton);
    vl->addWidget(destGroup);
    {
        const QString dir = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation).isEmpty()
                                ? QStandardPaths::writableLocation(QStandardPaths::HomeLocation)
                                : QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
        const QString name = sanitizeFileName(project_.name) + QStringLiteral(".wav");
        destEdit_->setText((dir.isEmpty() ? QDir::homePath() : dir) + QLatin1Char('/') + name);
    }
    connect(browseButton, &QPushButton::clicked, this, [this] {
        const auto fmt = engine::ExportFormat(formatBox_->currentIndex() == 1
                                                  ? engine::ExportFormat::Flac
                                                  : engine::ExportFormat::Wav);
        const QString filter = fmt == engine::ExportFormat::Flac
                                   ? QStringLiteral("FLAC (*.flac)")
                                   : QStringLiteral("WAV (*.wav)");
        const QString start = destEdit_->text().isEmpty() ? QString() : destEdit_->text();
        const QString path = QFileDialog::getSaveFileName(this, QStringLiteral("Export as"), start, filter);
        if (!path.isEmpty())
            destEdit_->setText(ensureExtension(
                path, fmt == engine::ExportFormat::Flac ? QStringLiteral("flac") : QStringLiteral("wav")));
    });
    connect(destEdit_, &QLineEdit::textChanged, this, [this] {
        errorLabel_->clear();
        revealButton_->setEnabled(false);
    });

    // --- Progress ---
    errorLabel_ = new QLabel(this);
    errorLabel_->setWordWrap(true);
    errorLabel_->setProperty("role", QStringLiteral("danger"));
    vl->addWidget(errorLabel_);
    progressLabel_ = new QLabel(QStringLiteral("Ready."), this);
    progressLabel_->setWordWrap(true);
    progressLabel_->setProperty("role", QStringLiteral("secondary"));
    vl->addWidget(progressLabel_);
    progressBar_ = new QProgressBar(this);
    progressBar_->setRange(0, 1000);
    progressBar_->setValue(0);
    vl->addWidget(progressBar_);

    // --- Buttons ---
    auto* buttons = new QHBoxLayout();
    buttons->setSpacing(metrics::space(2));
    startButton_ = new QPushButton(QStringLiteral("Export"), this);
    startButton_->setProperty("variant", QStringLiteral("primary"));
    revealButton_ = new QPushButton(QStringLiteral("Reveal file"), this);
    closeButton_ = new QPushButton(QStringLiteral("Close"), this);
    closeButton_->setProperty("variant", QStringLiteral("ghost"));
    startButton_->setDefault(true);
    revealButton_->setEnabled(false);
    buttons->addWidget(startButton_);
    buttons->addWidget(revealButton_);
    buttons->addStretch(1);
    buttons->addWidget(closeButton_);
    vl->addLayout(buttons);

    connect(startButton_, &QPushButton::clicked, this, &ExportDialog::onStartPressed);
    connect(closeButton_, &QPushButton::clicked, this, &QDialog::reject);
    connect(revealButton_, &QPushButton::clicked, this, [this] {
        if (!lastDestination_.isEmpty() && QFileInfo(lastDestination_).exists())
            QDesktopServices::openUrl(QUrl::fromLocalFile(lastDestination_));
    });
}

void ExportDialog::rebuildBitDepthOptions(bool keepSelection)
{
    const int previous = keepSelection ? bitDepthBox_->currentData().toInt() : 0;
    const auto format = formatBox_->currentIndex() == 1 ? engine::ExportFormat::Flac
                                                          : engine::ExportFormat::Wav;
    bitDepthBox_->blockSignals(true);
    bitDepthBox_->clear();
    if (format == engine::ExportFormat::Wav) {
        bitDepthBox_->addItem(QStringLiteral("32-bit float (bit-exact)"), 32);
        bitDepthBox_->addItem(QStringLiteral("24-bit PCM (TPDF dither)"), 24);
        bitDepthBox_->addItem(QStringLiteral("16-bit PCM (TPDF dither)"), 16);
    } else {
        bitDepthBox_->addItem(QStringLiteral("24-bit PCM (TPDF dither)"), 24);
        bitDepthBox_->addItem(QStringLiteral("16-bit PCM (TPDF dither)"), 16);
    }
    const int wanted = keepSelection && previous != 0 ? previous : lastBitDepth_;
    const int index = bitDepthBox_->findData(wanted);
    bitDepthBox_->setCurrentIndex(index >= 0 ? index : 0);
    bitDepthBox_->blockSignals(false);
}

void ExportDialog::onFormatChanged(int index)
{
    const auto format = index == 1 ? engine::ExportFormat::Flac : engine::ExportFormat::Wav;
    // Keep the destination extension honest when the format flips.
    const QString ext = format == engine::ExportFormat::Flac ? QStringLiteral("flac")
                                                              : QStringLiteral("wav");
    const QString other = format == engine::ExportFormat::Flac ? QStringLiteral("wav")
                                                                : QStringLiteral("flac");
    const QString dest = destEdit_->text();
    if (!dest.isEmpty() && QFileInfo(dest).suffix().compare(other, Qt::CaseInsensitive) == 0)
        destEdit_->setText(ensureExtension(dest, ext));
    rebuildBitDepthOptions(true);
    formatNote_->setText(
        format == engine::ExportFormat::Flac
            ? QStringLiteral("FLAC is lossless PCM. MP3 export is not available in v1.")
            : QStringLiteral("WAV 32-bit float carries the 48 kHz master bit-exactly. "
                             "MP3 export is not available in v1."));
}

void ExportDialog::setControlsEnabled(bool enabled)
{
    rangeBox_->setEnabled(enabled);
    formatBox_->setEnabled(enabled);
    bitDepthBox_->setEnabled(enabled);
    destEdit_->setEnabled(enabled);
}

QString ExportDialog::formatSampleRange(int64_t start, int64_t frames) const
{
    const int rate = project_.sampleRate > 0 ? project_.sampleRate : 48000;
    return QStringLiteral("%1 – %2 (%L3 frames @ %4 kHz)")
        .arg(formatTime(start, rate))
        .arg(formatTime(start + frames, rate))
        .arg(frames)
        .arg(rate / 1000);
}

void ExportDialog::onStartPressed()
{
    if (running_) {
        // Non-repeatable Cancelling state: one press, the terminal state
        // arrives via finished().
        worker_->cancel();
        startButton_->setEnabled(false);
        progressLabel_->setText(QStringLiteral("Cancelling…"));
        return;
    }
    errorLabel_->clear();
    revealButton_->setEnabled(false);
    if (ranges_.isEmpty()) {
        errorLabel_->setText(QStringLiteral("No export range available."));
        return;
    }
    const int rangeIndex = rangeBox_->currentIndex();
    if (rangeIndex < 0 || rangeIndex >= ranges_.size()) {
        errorLabel_->setText(QStringLiteral("Choose an export range first."));
        return;
    }
    const auto& range = ranges_[rangeIndex];
    const auto format = formatBox_->currentIndex() == 1 ? engine::ExportFormat::Flac
                                                          : engine::ExportFormat::Wav;
    const int bitDepth = bitDepthBox_->currentData().toInt();
    const QString ext = format == engine::ExportFormat::Flac ? QStringLiteral("flac")
                                                              : QStringLiteral("wav");
    const QString destination = ensureExtension(destEdit_->text().trimmed(), ext);
    destEdit_->setText(destination);

    engine::ExportOptions opts;
    opts.destination = destination;
    opts.startSample = range.start;
    opts.frames = range.frames;
    opts.format = format;
    opts.bitDepth = bitDepth;
    opts.ditherSeed = engine::kDefaultDitherSeed;
    lastFormat_ = format;
    lastBitDepth_ = bitDepth;

    QString validationError;
    if (!engine::validateExport(project_, opts, &validationError)) {
        errorLabel_->setText(validationError);
        progressLabel_->setText(QStringLiteral("Ready — fix the problem above, then Export again."));
        return;
    }

    worker_ = new engine::ExportWorker(project_, opts, this);
    connect(worker_, &engine::ExportWorker::progress, this, &ExportDialog::onProgress);
    connect(worker_, &engine::ExportWorker::finished, this, &ExportDialog::onFinished);
    running_ = true;
    setControlsEnabled(false);
    progressBar_->setValue(0);
    progressLabel_->setText(
        QStringLiteral("Exporting %1 · %2").arg(QFileInfo(destination).fileName(), range.display));
    startButton_->setText(QStringLiteral("Cancel"));
    startButton_->setEnabled(true);
    worker_->start();
}

void ExportDialog::onProgress(const engine::ExportProgress& p)
{
    const int pct = p.framesTotal > 0 ? int(1000.0 * double(p.framesDone) / double(p.framesTotal)) : 0;
    progressBar_->setValue(pct);
    progressLabel_->setText(
        QStringLiteral("%1 · %L2 / %L3 frames · %L4 KB rendered").arg(p.stage).arg(p.framesDone).arg(
            p.framesTotal).arg(p.bytesWritten / 1024));
    errorLabel_->clear();
}

void ExportDialog::onFinished(const engine::ExportResult& r)
{
    running_ = false;
    setControlsEnabled(true);
    startButton_->setText(QStringLiteral("Export"));
    startButton_->setEnabled(true);
    if (r.ok) {
        progressBar_->setValue(1000);
        lastDestination_ = r.destination;
        revealButton_->setEnabled(QFileInfo(r.destination).exists());
        const QString ditherText = r.bitDepth == 32 && r.format == engine::ExportFormat::Wav
                                       ? QStringLiteral("no dither (float)")
                                       : QStringLiteral("seed 0x%1").arg(QString::number(r.ditherSeed, 16));
        progressLabel_->setText(
            QStringLiteral("Done: %1 · %L2 frames @ %3 kHz · %4-bit · %5 · %L6 bytes")
                .arg(QFileInfo(r.destination).fileName())
                .arg(r.frames)
                .arg(r.sampleRate / 1000)
                .arg(r.bitDepth)
                .arg(ditherText)
                .arg(r.bytes));
        errorLabel_->clear();
    } else {
        lastDestination_.clear();
        revealButton_->setEnabled(false);
        if (r.cancelled) {
            progressLabel_->setText(QStringLiteral("Export cancelled — no file was created."));
            progressBar_->setValue(0);
            errorLabel_->clear();
        } else {
            errorLabel_->setText(r.error);
            progressLabel_->setText(QStringLiteral("Export failed — no file was created. Fix the problem and try again."));
            progressBar_->setValue(0);
        }
    }
    if (worker_) {
        worker_->deleteLater();
        worker_ = nullptr;
    }
}

void ExportDialog::closeEvent(QCloseEvent* event)
{
    if (running_) {
        event->ignore();
        // Keep the dialog (and its Cancel) visible until the worker reports.
        errorLabel_->setText(QStringLiteral("Export is running — press Cancel first."));
        return;
    }
    QDialog::closeEvent(event);
}

} // namespace ses::ui
