#include "ui/panels/AiPanel.h"

#include "inference/Catalog.h"
#include "inference/abi/Runtime.h"
#include "ui/theme/Icons.h"
#include "ui/theme/Metrics.h"
#include "ui/theme/ThemeManager.h"

#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QScrollArea>
#include <QToolButton>
#include <QVBoxLayout>

namespace ses::ui {

namespace {

QFrame* entryCard(const ses::inference::CatalogEntry& e, QWidget* parent)
{
    auto* card = new QFrame(parent);
    card->setObjectName(QStringLiteral("Card"));
    card->setProperty("status", QStringLiteral("pending"));
    auto* vl = new QVBoxLayout(card);
    vl->setContentsMargins(metrics::space(4), metrics::space(3), metrics::space(4),
                           metrics::space(3));
    vl->setSpacing(metrics::space(2));

    auto* top = new QHBoxLayout;
    top->setSpacing(metrics::space(2));
    auto* name = new QLabel(e.name, card);
    QFont nf = name->font();
    nf.setPixelSize(metrics::fontBase());
    nf.setBold(true);
    name->setFont(nf);
    auto* params = new QLabel(e.params, card);
    params->setObjectName(QStringLiteral("Badge"));
    params->setToolTip(QStringLiteral("Verified parameter count"));
    top->addWidget(name);
    top->addStretch(1);
    top->addWidget(params);
    vl->addLayout(top);

    auto* meta = new QLabel(QStringLiteral("%1 · %2%3").arg(e.license, e.sizeNote,
                               e.bundled ? QStringLiteral(" · bundled") : (e.optIn ? QStringLiteral(" · opt-in") : QString())), card);
    meta->setProperty("role", QStringLiteral("secondary"));
    meta->setWordWrap(true);
    vl->addWidget(meta);

    if (!e.note.isEmpty()) {
        auto* note = new QLabel(e.note, card);
        note->setProperty("role", QStringLiteral("secondary"));
        note->setWordWrap(true);
        vl->addWidget(note);
    }

    auto* bottom = new QHBoxLayout;
    bottom->setSpacing(metrics::space(2));
    auto* state = new QLabel(e.bundled ? QStringLiteral("Ships with the app") : QStringLiteral("Not installed"), card);
    state->setProperty("role", QStringLiteral("secondary"));
    auto* run = new QPushButton(QStringLiteral("Run"), card);
    run->setProperty("variant", QStringLiteral("primary"));
    run->setEnabled(false);
    run->setToolTip(QStringLiteral(
        "Model management and inference jobs are not enabled in this build yet."));
    bottom->addWidget(state);
    bottom->addStretch(1);
    bottom->addWidget(run);
    vl->addLayout(bottom);
    return card;
}

} // namespace

AiPanel::AiPanel(core::ProjectModel* model, QWidget* parent)
    : QWidget(parent), model_(model)
{
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    auto* scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    auto* body = new QWidget(scroll);
    auto* vl = new QVBoxLayout(body);
    vl->setContentsMargins(metrics::space(4), metrics::space(4), metrics::space(4),
                           metrics::space(4));
    vl->setSpacing(metrics::space(3));

    scope_ = new QLabel(QStringLiteral("Whole project · select clips to set scope"), body);
    scope_->setProperty("role", QStringLiteral("secondary"));
    scope_->setWordWrap(true);
    vl->addWidget(scope_);

    auto* info = new QFrame(body);
    info->setObjectName(QStringLiteral("Card"));
    auto* il = new QVBoxLayout(info);
    il->setContentsMargins(metrics::space(4), metrics::space(3), metrics::space(4),
                           metrics::space(3));
    il->setSpacing(metrics::space(1));
    auto* it = new QLabel(QStringLiteral("Private by design"), info);
    QFont tf = it->font();
    tf.setPixelSize(metrics::fontBase());
    tf.setBold(true);
    it->setFont(tf);
    const ses::inference::abi::RuntimeInfo runtime =
        ses::inference::abi::inspectRuntime();
    QString runtimeMessage;
    if (!runtime.linked) {
        runtimeMessage = QStringLiteral(
            "The audio.cpp runtime is not configured in this build. Editing and playback remain available offline.");
    } else if (!runtime.compatible) {
        runtimeMessage = QStringLiteral(
            "%1 Editing and playback remain available offline.")
            .arg(runtime.message);
    } else {
        runtimeMessage = QStringLiteral(
            "%1 Model installation and inference jobs are not enabled in this build yet.")
            .arg(runtime.message);
    }
    auto* id = new QLabel(runtimeMessage, info);
    id->setProperty("role", QStringLiteral("secondary"));
    id->setWordWrap(true);
    il->addWidget(it);
    il->addWidget(id);
    vl->addWidget(info);

    auto* header = new QLabel(QStringLiteral("Available models"), body);
    header->setProperty("role", QStringLiteral("title"));
    vl->addWidget(header);

    auto* modelsToggle = new QToolButton(body);
    modelsToggle->setText(QStringLiteral("Show model catalog"));
    modelsToggle->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    modelsToggle->setArrowType(Qt::RightArrow);
    modelsToggle->setCheckable(true);
    auto* catalog = new QWidget(body);
    auto* catalogLayout = new QVBoxLayout(catalog);
    catalogLayout->setContentsMargins(0, metrics::space(1), 0, 0);
    catalogLayout->setSpacing(metrics::space(3));
    const auto section = [&](const QString& title, std::initializer_list<ses::inference::Capability> caps) {
        auto* category = new QLabel(title, catalog);
        category->setProperty("role", QStringLiteral("tertiary"));
        catalogLayout->addWidget(category);
        for (const auto& e : ses::inference::catalog())
            for (auto c : caps)
                if (e.capability == c)
                    catalogLayout->addWidget(entryCard(e, catalog));
    };
    section(QStringLiteral("Transcribe"), { ses::inference::Capability::Asr });
    section(QStringLiteral("Enhance"), { ses::inference::Capability::Enhance, ses::inference::Capability::SuperRes });
    section(QStringLiteral("Speech"), { ses::inference::Capability::Tts });
    section(QStringLiteral("Voice"), { ses::inference::Capability::VoiceConversion });
    section(QStringLiteral("Music"), { ses::inference::Capability::Music });
    catalog->setVisible(false);
    connect(modelsToggle, &QToolButton::toggled, this, [modelsToggle, catalog](bool on) {
        modelsToggle->setArrowType(on ? Qt::DownArrow : Qt::RightArrow);
        modelsToggle->setText(on ? QStringLiteral("Hide model catalog") : QStringLiteral("Show model catalog"));
        catalog->setVisible(on);
    });
    vl->addWidget(modelsToggle);
    vl->addWidget(catalog);

    vl->addStretch(1);
    scroll->setWidget(body);
    outer->addWidget(scroll);
}

void AiPanel::setSelectionScope(const QStringList& clipIds)
{
    if (clipIds.isEmpty()) {
        scope_->setText(QStringLiteral("Whole project · select clips to set scope"));
        return;
    }
    QStringList names;
    for (const auto& id : clipIds) {
        const auto* c = model_->project().clipById(id);
        if (c)
            names.append(c->name.isEmpty() ? QStringLiteral("(unnamed)") : c->name);
    }
    scope_->setText(QStringLiteral("%1 clip(s) · %2").arg(clipIds.size()).arg(names.join(QStringLiteral(", "))));
}

} // namespace ses::ui