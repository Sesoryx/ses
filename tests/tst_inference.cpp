#include "inference/abi/Runtime.h"
#include "inference/Catalog.h"

#include <QtTest>

using namespace ses::inference::abi;

class InferenceAbiTest final : public QObject {
    Q_OBJECT

private slots:
    void acceptsSameMajorAbi()
    {
        const auto expected = (0u << 16) | (3u << 8);
        const auto olderMinor = (0u << 16) | (2u << 8) | 7u;
        const auto newerMinor = (0u << 16) | (4u << 8);

        QVERIFY(hasCompatibleMajor(expected, expected));
        QVERIFY(hasCompatibleMajor(expected, olderMinor));
        QVERIFY(hasCompatibleMajor(expected, newerMinor));
    }

    void rejectsDifferentMajorAbi()
    {
        const auto expected = (0u << 16) | (3u << 8);
        const auto incompatible = (1u << 16) | (3u << 8);

        QVERIFY(!hasCompatibleMajor(expected, incompatible));
    }

    void gatesOptionalSymbolsByRuntimeMinor()
    {
        const auto abi02 = (0u << 16) | (2u << 8);
        const auto abi03 = (0u << 16) | (3u << 8);
        const auto wrongMajor = (1u << 16) | (9u << 8);

        QVERIFY(supportsFeature(abi02, OptionalFeature::RequestOptionArrays));
        QVERIFY(!supportsFeature(abi02, OptionalFeature::LogCallback));
        QVERIFY(supportsFeature(abi03, OptionalFeature::LogCallback));
        QVERIFY(!supportsFeature(wrongMajor, OptionalFeature::LogCallback));
    }

    void reportsRuntimeConfiguration()
    {
        const RuntimeInfo runtime = inspectRuntime();
#if defined(SES_HAS_AUDIOCPP)
        QVERIFY(runtime.linked);
        QVERIFY2(runtime.compatible, qPrintable(runtime.message));
        QVERIFY(!runtime.message.isEmpty());
#else
        QVERIFY(!runtime.linked);
        QVERIFY(!runtime.compatible);
        QVERIFY(runtime.message.contains(QStringLiteral("not configured")));
#endif
    }

    void catalogUsesPinnedBuildTargets()
    {
        const auto& entries = ses::inference::catalog();
        bool foundNiagara = false;
        bool foundSenseVoice = false;
        bool foundPocketTts = false;
        bool foundSanotts = false;
        bool foundMagenta = false;
        bool foundTinyVoca = false;
        for (const auto& entry : entries) {
            foundNiagara |= entry.packageId == QStringLiteral("niagara_19m_f32")
                && entry.buildTargetId == QStringLiteral("niagara_asr");
            foundSenseVoice |= entry.packageId == QStringLiteral("sensevoice_small_q8")
                && entry.buildTargetId == QStringLiteral("sense_asr");
            foundPocketTts |= entry.packageId
                == QStringLiteral("pocket_tts_small_english_2m_f32")
                && entry.buildTargetId == QStringLiteral("pocket_tts_small");
            foundSanotts |= entry.packageId == QStringLiteral("sanotts_tr_orig")
                && entry.buildTargetId == QStringLiteral("sanotts");
            foundMagenta |= entry.packageId == QStringLiteral("magenta_realtime_2_small_f16")
                && entry.buildTargetId == QStringLiteral("magenta_realtime_2");
            foundTinyVoca |= entry.buildTargetId == QStringLiteral("tiny_voca");
        }
        QVERIFY(foundNiagara);
        QVERIFY(foundSenseVoice);
        QVERIFY(foundPocketTts);
        QVERIFY(foundSanotts);
        QVERIFY(foundMagenta);
        QVERIFY(!foundTinyVoca);
    }
};

QTEST_GUILESS_MAIN(InferenceAbiTest)
#include "tst_inference.moc"
