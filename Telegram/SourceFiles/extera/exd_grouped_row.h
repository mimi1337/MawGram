#pragma once

#include "ui/widgets/buttons.h"
#include "ui/style/style_core.h"

#include <QtGui/QPainterPath>

namespace Extera::Md3 {

inline int RowGap() {
	return std::max(1, style::ConvertScale(1));
}

// The same colors as Ui::PaintGroupedRow() uses for a row without a hover.
inline QColor RowBg(QColor base, QColor fg) {
	if (style::Md3ExpressiveSurface()) {
		const auto dark = (base.lightness() < 128);
		return style::CurrentMd3Palette(dark).surfaceContainerHigh;
	}
	const auto mix = [](int a, int b) {
		return int(base::SafeRound(a + (b - a) * 0.055));
	};
	return QColor(
		mix(base.red(), fg.red()),
		mix(base.green(), fg.green()),
		mix(base.blue(), fg.blue()),
		base.alpha());
}

inline QPainterPath RowShape(QRectF r, bool first, bool last) {
	const auto limit = std::max(std::min(r.width(), r.height()) / 2., 0.);
	const auto big = std::min<double>(style::ConvertScale(18), limit);
	const auto small = std::min<double>(style::ConvertScale(4), limit);
	const auto top = first ? big : small;
	const auto bottom = last ? big : small;
	auto path = QPainterPath();
	path.moveTo(r.left() + top, r.top());
	path.lineTo(r.right() - top, r.top());
	path.arcTo(r.right() - 2 * top, r.top(), 2 * top, 2 * top, 90, -90);
	path.lineTo(r.right(), r.bottom() - bottom);
	path.arcTo(
		r.right() - 2 * bottom,
		r.bottom() - 2 * bottom,
		2 * bottom,
		2 * bottom,
		0,
		-90);
	path.lineTo(r.left() + bottom, r.bottom());
	path.arcTo(
		r.left(),
		r.bottom() - 2 * bottom,
		2 * bottom,
		2 * bottom,
		270,
		-90);
	path.lineTo(r.left(), r.top() + top);
	path.arcTo(r.left(), r.top(), 2 * top, 2 * top, 180, -90);
	path.closeSubpath();
	return path;
}

} // namespace Extera::Md3
