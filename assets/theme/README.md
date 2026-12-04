# ses theme system

Single source of truth for the whole UI (`docs/DESIGN.md` §10.10). No widget
defines its own colors, spacing, radii, or type sizes; everything resolves
through reusable **design tokens**.

## Files

| File | Role |
|---|---|
| `tokens.dark.json` / `tokens.light.json` | Token values per theme. **Identical key sets** in both files (gated by `tst_ui::tokenSchema`). |
| `app.qss.template` | One application-wide Qt Style Sheet. `@token` placeholders are substituted by `ThemeManager`. **Do not edit generated output; edit this template + tokens.** |
| `src/ui/theme/ThemeManager.{h,cpp}` | The one apply path (startup / toggle / system-change, memoized). Builds QSS → `qApp->setStyleSheet`, fills `QPalette`, re-tints icons, emits `themeChanged`. Exposes `color()`, `token()`, `pixels()`, `contrastRatio()`. |
| `src/ui/theme/Metrics.h` | `ses::ui::metrics::` C++ accessors (`space(1..7)`, `radius*()`, `font*()`, `controlHeight()`) reading the **same** token JSON for layout code. |
| `src/ui/theme/Icons.{h,cpp}` | Monochrome SVG tinted at runtime (`text` / `accent` / disabled), keyed on theme generation. |

## Tokens

**Color** — `bg`, `bgAlt`, `panel`, `panelAlt`, `border`, `borderStrong`,
`borderControl`, `text`, `textSecondary`, `textTertiary`, `accent`,
`accentHover`, `accentText`, `danger`, `warning`, `ok`, `waveform`,
`waveformPeak`, `clipFill`, `clipFillAlt`, `automation`, `selection`,
`playhead`, `ruler`, `grid`.

- `border` / `borderStrong`: decorative hairlines between surfaces.
- `borderControl`: **interactive control boundary**, WCAG 1.4.11 ≥ 3:1 vs
  every surface; backed by `QPalette::Accent` → `palette(accent)`.
- `accent`: single accent; `accentText`: text on accent.
- Semantic `danger` / `warning` / `ok`; never information-by-color-alone.

**Spacing** — `space1`…`space7` = **4 · 8 · 12 · 16 · 24 · 32 · 48 px**
(4px base scale; `metrics::space(n)`).

**Radii** — `radiusSmall` 6 · `radius` 10 · `radiusLarge` 14 · `radiusPill`.

**Type** — five-step scale `fontMicro` 10 · `fontSmall` 11 · `fontBase` 13 ·
`fontTitle` 15 · `fontDisplay` 20 (px); weights 400/500/600/700; `role`
property `secondary` / `tertiary` / `title` / `display` on `QLabel`.
Controls: `controlHeight` 32 · `controlHeightSmall` 24. System UI font.

## Contrast (accessible)

Gated in `tests/tst_ui.cpp::tokenContrast`, both themes:

- **Text** `text` / `textSecondary` / `textTertiary` ≥ **4.5:1** (WCAG AA) on
  `bg` & `panel`; `accentText` ≥ 4.5:1 on `accent`.
- **Non-text** `borderControl` & `accent` ≥ **3:1** (WCAG 1.4.11) on
  `bg` / `panel` / `bgAlt`.
- Secondary text uses the contrast-checked role, **never `QPalette::Mid`**.
- Visible `:focus` rings; logical tab order; no focus-by-color-alone.

## Styling conventions

- **Object names + dynamic properties**, never per-widget stylesheets:
  `setObjectName("Panel")`, `setProperty("variant", "primary")`, re-polish with
  `style()->unpolish/polish`. Variants: button `primary`/`ghost`;
  `QToolButton` `transport`/`chip`/`mode`/`mini`; `QLabel` `role=…`.
- Custom painted surfaces (`TimelineWidget`, `AbFader`, `LevelMeter`, …) read
  `ThemeManager::color(token)` + `metrics::`, repaint on `themeChanged`.
- **Responsive**: layouts + stretch, `QScrollArea`, `QSplitter`, sensible
  minimum sizes, no fixed sizes that block shrinking; window min 1000×620.

## Editing a token

1. Change value in **both** `tokens.dark.json` and `tokens.light.json`.
2. Keep WCAG contrast targets (`tokenContrast`) and key parity (`tokenSchema`).
3. Run `ctest -R ui`. No re-parse cost: theme switch re-polishes (<100 ms).
