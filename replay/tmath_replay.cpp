#include "tmath_replay.h"

#include <QtCore/QDebug>
#include <QtCore/QHash>
#include <QtCore/QSet>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QtMath>
#include <QtGui/QBrush>
#include <QtGui/QColor>
#include <QtGui/QFont>
#include <QtGui/QFontDatabase>
#include <QtGui/QFontInfo>
#include <QtGui/QFontMetricsF>
#include <QtGui/QPainter>
#include <QtGui/QPainterPath>
#include <QtGui/QPen>
#include <QtGui/QTransform>

#include <map>
#include <mutex>
#include <optional>
#include <vector>

namespace tmath {
namespace {

// MicroTeX's style bits, Cap and Join values, as the ops carry them.
constexpr auto kBold = 1;
constexpr auto kItalic = 2;
constexpr auto kCapRound = 1;
constexpr auto kCapSquare = 2;
constexpr auto kJoinBevel = 0;
constexpr auto kJoinRound = 2;
constexpr auto kBlack = 0xFF000000U;

std::mutex Mutex;

// MicroTeX made every string through std::wstring and QString's
// fromStdWString(), cut at the first NUL. On Windows that is fromUtf16(),
// which also drops a leading byte order mark, so match it everywhere.
[[nodiscard]] QString Text(const uint16_t *text, size_t length) {
	auto result = QString::fromUtf16(
		reinterpret_cast<const char16_t*>(text),
		qsizetype(length));
	const auto index = result.indexOf(QChar(0));
	if (index != -1) {
		result.truncate(index);
	}
	return result;
}

[[nodiscard]] QString Family(const uint8_t *family, size_t length) {
	return QString::fromUtf8(
		reinterpret_cast<const char*>(family),
		qsizetype(length));
}

// A system font sharing a family name with a bundled one (texlive installs
// cmmi10 and the like) can shadow it, so log a family that resolves to
// another one. Capped, as text runs bring arbitrary family names here.
void WarnIfResolvedDifferently(const QFont &font, const QString &family) {
	constexpr auto kMaxCheckedFamilies = 256;
	static auto checked = QSet<QString>();
	{
		const auto lock = std::lock_guard(Mutex);
		if (family.isEmpty()
			|| checked.contains(family)
			|| checked.size() >= kMaxCheckedFamilies) {
			return;
		}
		checked.insert(family);
	}
	const auto info = QFontInfo(font);
	if (info.family().compare(family, Qt::CaseInsensitive) != 0) {
		qWarning()
			<< "tmath: font family"
			<< family
			<< "resolved to"
			<< info.family();
	}
}

// Font_qt(family, style, size).
[[nodiscard]] QFont TextFont(
		const QString &family,
		int32_t style,
		float size) {
	auto result = QFont();
	result.setFamily(family);
	result.setPixelSize(qMax(1, int(qRound(size))));
	result.setBold((style & kBold) != 0);
	result.setItalic((style & kItalic) != 0);
	WarnIfResolvedDifferently(result, family);
	return result;
}

// Font_qt(file, 1), kept for the process as MicroTeX's FontInfo kept it.
[[nodiscard]] const QFont *TexFont(int32_t id) {
	static auto fonts = std::map<int32_t, QFont>();
	static auto families = QHash<QString, QString>();

	auto length = size_t();
	const auto file = tmath_font_file(id, &length);
	if (!file) {
		return nullptr;
	}
	auto lock = std::unique_lock(Mutex);
	if (const auto i = fonts.find(id); i != end(fonts)) {
		return &i->second;
	}
	// tmath_fonts.qrc bundles the tmath_font_file() paths under :/tmath/.
	const auto path = QStringLiteral(":/tmath/") + Family(file, length);
	auto font = QFont();
	font.setPixelSize(1);
	auto loaded = std::optional<QString>();
	if (const auto i = families.constFind(path); i != families.cend()) {
		font.setFamily(*i);
	} else {
		const auto index = QFontDatabase::addApplicationFont(path);
		const auto list = (index != -1)
			? QFontDatabase::applicationFontFamilies(index)
			: QStringList();
		if (index == -1) {
			qWarning() << "tmath: failed to load font file" << path;
		} else if (list.isEmpty()) {
			qWarning() << "tmath: no font families in" << path;
		} else {
			families.insert(path, list.front());
			font.setFamily(list.front());
			loaded = list.front();
		}
	}
	const auto result = &fonts.emplace(id, font).first->second;
	lock.unlock();
	if (loaded) {
		WarnIfResolvedDifferently(*result, *loaded);
	}
	return result;
}

// Graphics2D_qt, with only the state its drawing reads.
class Graphics final {
public:
	explicit Graphics(QPainter &painter) : _painter(painter) {
		applyPen();
	}

	void setColor(uint32_t color) {
		_color = color;
		applyPen();
	}
	void setStroke(float width, int32_t cap, int32_t join, float miter) {
		_width = width;
		_cap = cap;
		_join = join;
		_miter = miter;
		applyPen();
	}
	void setStrokeWidth(float width) {
		_width = width;
		applyPen();
	}
	void setFont(const QFont *font) {
		_font = font;
	}
	void translate(float dx, float dy) {
		_painter.translate(dx, dy);
	}
	void scale(float sx, float sy) {
		_painter.scale(sx, sy);
	}
	void rotate(float angle) {
		_painter.rotate(qRadiansToDegrees(angle));
	}
	void rotate(float angle, float px, float py) {
		_painter.translate(px, py);
		_painter.rotate(qRadiansToDegrees(angle));
		_painter.translate(-px, -py);
	}
	void reset() {
		_painter.setTransform(QTransform());
	}
	void drawText(const QString &text, float x, float y) {
		drawTextAsPath(_font ? *_font : defaultFont(), text, x, y);
	}

	// Glyphs are filled as outlines: glyph fonts are 1px and get their size
	// from the painter transform, while FreeType 2.14.2+ refuses to rasterize
	// bitmaps over 10-16 ppem with FT_Err_Raster_Overflow, leaving them blank:
	// https://gitlab.freedesktop.org/freetype/freetype/-/commit/341049a95bacfc5debf6c9daf537b7acec27f3dd
	void drawTextAsPath(
			const QFont &font,
			const QString &text,
			float x,
			float y) {
		auto path = QPainterPath();
		path.setFillRule(Qt::WindingFill);
		path.addText(QPointF(x, y), font, text);
		_painter.save();
		_painter.setRenderHint(QPainter::Antialiasing, true);
		_painter.setPen(Qt::NoPen);
		_painter.fillPath(path, brush());
		_painter.restore();
	}
	void drawLine(float x1, float y1, float x2, float y2) {
		_painter.drawLine(QPointF(x1, y1), QPointF(x2, y2));
	}
	void drawRect(float x, float y, float w, float h) {
		_painter.drawRect(QRectF(x, y, w, h));
	}
	void fillRect(float x, float y, float w, float h) {
		_painter.fillRect(QRectF(x, y, w, h), brush());
	}
	void drawRoundRect(
			float x,
			float y,
			float w,
			float h,
			float rx,
			float ry) {
		_painter.drawRoundedRect(QRectF(x, y, w, h), rx, ry);
	}
	void fillRoundRect(
			float x,
			float y,
			float w,
			float h,
			float rx,
			float ry) {
		_painter.setPen(QPen(Qt::NoPen));
		_painter.setBrush(brush());
		_painter.drawRoundedRect(QRectF(x, y, w, h), rx, ry);
		applyPen();
		_painter.setBrush(QBrush());
	}

private:
	[[nodiscard]] QBrush brush() const {
		return QBrush(QColor(
			int((_color >> 16) & 0xFF),
			int((_color >> 8) & 0xFF),
			int(_color & 0xFF),
			int(_color >> 24)));
	}
	void applyPen() {
		const auto cap = (_cap == kCapRound)
			? Qt::RoundCap
			: (_cap == kCapSquare)
			? Qt::SquareCap
			: Qt::FlatCap;
		const auto join = (_join == kJoinBevel)
			? Qt::BevelJoin
			: (_join == kJoinRound)
			? Qt::RoundJoin
			: Qt::MiterJoin;
		auto pen = QPen(brush(), _width, Qt::SolidLine, cap, join);
		pen.setMiterLimit(_miter);
		_painter.setPen(pen);
	}
	[[nodiscard]] const QFont &defaultFont() {
		if (!_defaultFont) {
			_defaultFont = TextFont(QStringLiteral("SansSerif"), 0, 20.f);
		}
		return *_defaultFont;
	}

	QPainter &_painter;
	uint32_t _color = kBlack;
	float _width = 1.f;
	int32_t _cap = kCapRound;
	int32_t _join = kJoinRound;
	float _miter = 0.f;
	const QFont *_font = nullptr;
	std::optional<QFont> _defaultFont;

};

[[nodiscard]] bool Valid(const TMathOp &op) {
	const auto text = (op.text != nullptr) || (op.text_len == 0);
	switch (op.kind) {
	case TMATH_OP_SET_COLOR:
	case TMATH_OP_SET_STROKE:
	case TMATH_OP_SET_STROKE_WIDTH:
	case TMATH_OP_TRANSLATE:
	case TMATH_OP_SCALE:
	case TMATH_OP_ROTATE:
	case TMATH_OP_ROTATE_AT:
	case TMATH_OP_RESET:
	case TMATH_OP_DRAW_CHAR:
	case TMATH_OP_DRAW_LINE:
	case TMATH_OP_DRAW_RECT:
	case TMATH_OP_FILL_RECT:
	case TMATH_OP_DRAW_ROUND_RECT:
	case TMATH_OP_FILL_ROUND_RECT:
		return true;
	case TMATH_OP_SET_FONT:
		return TexFont(op.ints[0]) != nullptr;
	case TMATH_OP_DRAW_TEXT:
		return text;
	case TMATH_OP_LAYOUT:
		return text && (op.family != nullptr || op.family_len == 0);
	}
	return false;
}

void Apply(const TMathOp &op, Graphics &graphics) {
	const auto v = op.values;
	switch (op.kind) {
	case TMATH_OP_SET_COLOR:
		graphics.setColor(op.color);
		break;
	case TMATH_OP_SET_STROKE:
		graphics.setStroke(v[0], op.ints[0], op.ints[1], v[1]);
		break;
	case TMATH_OP_SET_STROKE_WIDTH:
		graphics.setStrokeWidth(v[0]);
		break;
	case TMATH_OP_SET_FONT:
		graphics.setFont(TexFont(op.ints[0]));
		break;
	case TMATH_OP_TRANSLATE:
		graphics.translate(v[0], v[1]);
		break;
	case TMATH_OP_SCALE:
		graphics.scale(v[0], v[1]);
		break;
	case TMATH_OP_ROTATE:
		graphics.rotate(v[0]);
		break;
	case TMATH_OP_ROTATE_AT:
		graphics.rotate(v[0], v[1], v[2]);
		break;
	case TMATH_OP_RESET:
		graphics.reset();
		break;
	case TMATH_OP_DRAW_CHAR: {
		const auto unit = uint16_t(op.ints[0]);
		graphics.drawText(Text(&unit, 1), v[0], v[1]);
	} break;
	case TMATH_OP_DRAW_TEXT:
		graphics.drawText(Text(op.text, op.text_len), v[0], v[1]);
		break;
	case TMATH_OP_DRAW_LINE:
		graphics.drawLine(v[0], v[1], v[2], v[3]);
		break;
	case TMATH_OP_DRAW_RECT:
		graphics.drawRect(v[0], v[1], v[2], v[3]);
		break;
	case TMATH_OP_FILL_RECT:
		graphics.fillRect(v[0], v[1], v[2], v[3]);
		break;
	case TMATH_OP_DRAW_ROUND_RECT:
		graphics.drawRoundRect(v[0], v[1], v[2], v[3], v[4], v[5]);
		break;
	case TMATH_OP_FILL_ROUND_RECT:
		graphics.fillRoundRect(v[0], v[1], v[2], v[3], v[4], v[5]);
		break;
	case TMATH_OP_LAYOUT:
		graphics.drawTextAsPath(
			TextFont(
				Family(op.family, op.family_len),
				op.style,
				float(op.pixel_size)),
			Text(op.text, op.text_len),
			v[0],
			v[1]);
		break;
	}
}

} // namespace

TMathRect MeasureText(
		void *context,
		const uint8_t *family,
		size_t familyLength,
		int32_t style,
		int32_t pixelSize,
		const uint16_t *text,
		size_t textLength) {
	Q_UNUSED(context);
	try {
		const auto font = TextFont(
			Family(family, familyLength),
			style,
			float(pixelSize));
		const auto bounds = QFontMetricsF(font).boundingRect(
			Text(text, textLength));
		return TMathRect{
			float(bounds.left()),
			float(bounds.top()),
			float(bounds.width()),
			float(bounds.height()),
		};
	} catch (...) {
		return TMathRect();
	}
}

bool Replay(const TMathFormula *formula, QPainter &painter) {
	const auto count = tmath_op_count(formula);
	auto ops = std::vector<TMathOp>(count);
	for (auto i = size_t(0); i != count; ++i) {
		if (!tmath_op(formula, i, &ops[i]) || !Valid(ops[i])) {
			return false;
		}
	}
	auto graphics = Graphics(painter);
	for (const auto &op : ops) {
		Apply(op, graphics);
	}
	return true;
}

} // namespace tmath
