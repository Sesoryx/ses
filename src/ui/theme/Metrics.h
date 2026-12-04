#pragma once
// Metrics — the design-system scales (spacing, radii, type) read from the same
// token files as the QSS. Layout code asks for a step instead of hardcoding
// pixels, so shell, panels, and painted surfaces keep one rhythm (DESIGN §10.10).

#include "ui/theme/ThemeManager.h"

#include <QString>

namespace ses::ui::metrics {

inline int space(int step)
{
    switch (step) {
    case 1: return ThemeManager::instance()->pixels(QStringLiteral("space1"), 4);
    case 2: return ThemeManager::instance()->pixels(QStringLiteral("space2"), 8);
    case 3: return ThemeManager::instance()->pixels(QStringLiteral("space3"), 12);
    case 4: return ThemeManager::instance()->pixels(QStringLiteral("space4"), 16);
    case 5: return ThemeManager::instance()->pixels(QStringLiteral("space5"), 24);
    case 6: return ThemeManager::instance()->pixels(QStringLiteral("space6"), 32);
    case 7: return ThemeManager::instance()->pixels(QStringLiteral("space7"), 48);
    default: return 0;
    }
}

inline int radiusSmall()
{
    return ThemeManager::instance()->pixels(QStringLiteral("radiusSmall"), 6);
}

inline int radius()
{
    return ThemeManager::instance()->pixels(QStringLiteral("radius"), 10);
}

inline int radiusLarge()
{
    return ThemeManager::instance()->pixels(QStringLiteral("radiusLarge"), 14);
}

inline int fontMicro()
{
    return ThemeManager::instance()->pixels(QStringLiteral("fontMicro"), 10);
}

inline int fontSmall()
{
    return ThemeManager::instance()->pixels(QStringLiteral("fontSmall"), 11);
}

inline int fontBase()
{
    return ThemeManager::instance()->pixels(QStringLiteral("fontBase"), 13);
}

inline int fontTitle()
{
    return ThemeManager::instance()->pixels(QStringLiteral("fontTitle"), 15);
}

inline int fontDisplay()
{
    return ThemeManager::instance()->pixels(QStringLiteral("fontDisplay"), 20);
}

inline int controlHeight(bool small = false)
{
    return small ? ThemeManager::instance()->pixels(QStringLiteral("controlHeightSmall"), 24)
                 : ThemeManager::instance()->pixels(QStringLiteral("controlHeight"), 32);
}

} // namespace ses::ui::metrics
