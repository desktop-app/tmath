// Paints a tmath formula with QPainter and measures its text runs with Qt,
// exactly as MicroTeX's Qt backend (graphic_qt.cpp) did. The TeX fonts are
// in tmath_fonts.qrc: link it in and register it before painting.
#pragma once

#include "tmath.h"

class QPainter;

namespace tmath {

// The TMathMeasureText MicroTeX's TextLayout_qt::getBounds() answered with:
// QFontMetricsF::boundingRect() for the family, style and pixel size.
TMathRect MeasureText(
	void *context,
	const uint8_t *family,
	size_t familyLength,
	int32_t style,
	int32_t pixelSize,
	const uint16_t *text,
	size_t textLength);

// Paints a formula tmath_layout() returned as TeXRender::draw(g2, 0, 0) did
// through Graphics2D_qt on this painter. Checks the whole list first and
// paints nothing if any op is malformed: an unknown kind, an unknown font,
// missing text.
bool Replay(const TMathFormula *formula, QPainter &painter);

} // namespace tmath
