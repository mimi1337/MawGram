#include "info/peer_gifts/info_peer_gifts_supporter.h"

#include <QtCore/QPointer>
#include <QtGui/QFontMetricsF>
#include <QtGui/QLinearGradient>
#include <QtGui/QPainter>
#include <QtGui/QPainterPath>
#include <QtGui/QPen>
#include <QtGui/QRadialGradient>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QDialog>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <utility>

namespace Info::PeerGifts {
namespace {

constexpr auto kCardHeight = 118;

void PaintKomaru(QPainter &p, const QRectF &box, const QString &tier) {
	p.save();
	p.setPen(Qt::NoPen);
	p.setBrush(QColor(255, 255, 255, 30));
	p.setPen(QPen(QColor(255, 255, 255, 48), 1.));
	p.drawRoundedRect(box, 19., 19.);
	p.setPen(Qt::NoPen);

	const auto cx = box.center().x();
	const auto top = box.top();
	QColor fur(215, 222, 232);
	QColor furLight(246, 249, 255);
	QColor accent(112, 126, 150);
	QColor innerEar(201, 174, 190);
	if (tier == u"gold"_q) {
		fur = QColor(244, 185, 64);
		furLight = QColor(255, 233, 158);
		accent = QColor(126, 78, 18);
		innerEar = QColor(255, 208, 180);
	} else if (tier == u"diamond"_q) {
		fur = QColor(122, 226, 242);
		furLight = QColor(215, 252, 255);
		accent = QColor(30, 88, 130);
		innerEar = QColor(186, 174, 244);
	}

	// Cat ears.
	auto leftEar = QPainterPath();
	leftEar.moveTo(cx - 21., top + 26.);
	leftEar.lineTo(cx - 19., top + 6.);
	leftEar.quadTo(cx - 18., top + 3., cx - 15., top + 6.);
	leftEar.lineTo(cx - 4., top + 17.);
	leftEar.closeSubpath();
	auto rightEar = QPainterPath(leftEar);
	auto flip = QTransform();
	flip.translate(2. * cx, 0.);
	flip.scale(-1., 1.);
	rightEar = flip.map(leftEar);
	p.setBrush(fur);
	p.drawPath(leftEar);
	p.drawPath(rightEar);
	p.setBrush(innerEar);
	auto inner = QPainterPath();
	inner.moveTo(cx - 17., top + 21.);
	inner.lineTo(cx - 16., top + 11.);
	inner.lineTo(cx - 8., top + 18.);
	inner.closeSubpath();
	p.drawPath(inner);
	auto innerRight = flip.map(inner);
	p.drawPath(innerRight);

	// Komaru's round cat face.
	p.setBrush(furLight);
	p.drawEllipse(QRectF(cx - 23., top + 17., 46., 38.));
	// Soft cheek spots.
	p.setBrush(QColor(255, 255, 255, 120));
	p.drawEllipse(QPointF(cx, top + 47.), 10., 6.);
	p.setBrush(fur);
	p.drawEllipse(QPointF(cx - 17., top + 28.), 5., 5.);
	p.drawEllipse(QPointF(cx + 17., top + 28.), 5., 5.);

	// Eyes and highlights.
	p.setBrush(accent);
	p.drawEllipse(QPointF(cx - 8.5, top + 33.5), 2.5, 3.4);
	p.drawEllipse(QPointF(cx + 8.5, top + 33.5), 2.5, 3.4);
	p.setBrush(Qt::white);
	p.drawEllipse(QPointF(cx - 9.3, top + 32.4), .85, .85);
	p.drawEllipse(QPointF(cx + 7.7, top + 32.4), .85, .85);
	// Tiny nose and mouth.
	auto nose = QPainterPath();
	nose.moveTo(cx - 2.2, top + 38.4);
	nose.lineTo(cx + 2.2, top + 38.4);
	nose.lineTo(cx, top + 40.7);
	nose.closeSubpath();
	p.setBrush(innerEar);
	p.drawPath(nose);
	auto mouthPen = QPen(accent, 1.15);
	mouthPen.setCapStyle(Qt::RoundCap);
	p.setPen(mouthPen);
	p.setBrush(Qt::NoBrush);
	p.drawArc(QRectF(cx - 4.8, top + 40., 4.8, 4.6), 180 * 16, 180 * 16);
	p.drawArc(QRectF(cx, top + 40., 4.8, 4.6), 180 * 16, 180 * 16);
	// Whiskers.
	auto whisker = QPen(accent, 1.0);
	whisker.setCapStyle(Qt::RoundCap);
	p.setPen(whisker);
	for (const auto sign : { -1., 1. }) {
		p.drawLine(QPointF(cx + sign * 14., top + 40.), QPointF(cx + sign * 23., top + 38.5));
		p.drawLine(QPointF(cx + sign * 14., top + 43.), QPointF(cx + sign * 23., top + 44.5));
	}
	p.restore();
}

} // namespace

SupporterGiftCard::SupporterGiftCard(QWidget *parent)
: Ui::RpWidget(parent) {
	setFixedHeight(kCardHeight);
	setAttribute(Qt::WA_TransparentForMouseEvents, true);
}

void SupporterGiftCard::setGift(const Extera::SupporterGifts::Gift &gift) {
	_gift = gift;
	const auto tier = (_gift.artKey == u"gold"_q || _gift.artKey == u"diamond"_q)
		? _gift.artKey
		: u"silver"_q;
	Extera::SupporterGifts::EnsureArtwork(tier);
	update();
}

void SupporterGiftCard::paintEvent(QPaintEvent *e) {
	(void)e;
	if (!_gift) {
		return;
	}
	auto p = QPainter(this);
	p.setRenderHint(QPainter::Antialiasing, true);
	const auto r = QRectF(rect()).adjusted(1., 1., -1., -1.);
	if (r.width() < 150. || r.height() < 60.) {
		return;
	}
	auto shape = QPainterPath();
	shape.addRoundedRect(r, 22., 22.);

	const auto tier = (_gift.artKey == u"gold"_q || _gift.artKey == u"diamond"_q)
		? _gift.artKey
		: u"silver"_q;
	auto gradient = QLinearGradient(r.topLeft(), r.bottomRight());
	if (tier == u"gold"_q) {
		gradient.setColorAt(0., QColor(74, 35, 116));
		gradient.setColorAt(0.52, QColor(177, 73, 73));
		gradient.setColorAt(1., QColor(235, 159, 74));
	} else if (tier == u"diamond"_q) {
		gradient.setColorAt(0., QColor(44, 38, 115));
		gradient.setColorAt(0.52, QColor(20, 123, 166));
		gradient.setColorAt(1., QColor(122, 239, 235));
	} else {
		gradient.setColorAt(0., QColor(46, 51, 72));
		gradient.setColorAt(0.52, QColor(91, 107, 134));
		gradient.setColorAt(1., QColor(192, 202, 219));
	}
	p.fillPath(shape, gradient);

	p.save();
	p.setClipPath(shape);
	auto halo = QRadialGradient(QPointF(r.left() + r.width() * 0.72, r.top() + r.height() * 0.1), r.width() * 0.7);
	halo.setColorAt(0., QColor(255, 255, 255, 46));
	halo.setColorAt(1., QColor(255, 255, 255, 0));
	p.fillRect(r, halo);
	p.setPen(Qt::NoPen);
	p.setBrush(QColor(255, 255, 255, 30));
	p.drawEllipse(QPointF(r.right() - 54., r.top() + 22.), 56., 56.);
	p.setBrush(QColor(255, 255, 255, 22));
	p.drawEllipse(QPointF(r.right() - 6., r.bottom() + 2.), 78., 78.);
	for (const auto &star : {
			std::pair<float, float>{0.52f, 0.19f},
			std::pair<float, float>{0.61f, 0.76f},
			std::pair<float, float>{0.84f, 0.31f} }) {
		p.setBrush(QColor(255, 255, 255, 100));
		p.drawEllipse(QPointF(r.left() + r.width() * star.first, r.top() + r.height() * star.second), 1.8, 1.8);
	}
	p.restore();

	p.setPen(QPen(QColor(255, 255, 255, 55), 1.2));
	p.setBrush(Qt::NoBrush);
	p.drawPath(shape);

	const auto icon = QRectF(r.left() + 17., r.center().y() - 31., 62., 62.);
	const auto artwork = Extera::SupporterGifts::Artwork(tier);
	if (artwork.isNull()) {
		// The vector is shown only while the server-hosted PNG is loading.
		PaintKomaru(p, icon, tier);
	} else {
		p.setPen(QPen(QColor(255, 255, 255, 48), 1.));
		p.setBrush(QColor(255, 255, 255, 30));
		p.drawRoundedRect(icon, 19., 19.);
		p.setRenderHint(QPainter::SmoothPixmapTransform, true);
		p.drawImage(icon.adjusted(3., 3., -3., -3.), artwork);
	}

	const auto textLeft = icon.right() + 15.;
	const auto pillWidth = 68.;
	const auto textRight = r.right() - 18. - pillWidth - 10.;
	auto font = p.font();
	font.setFamily(u"Segoe UI"_q);
	font.setPixelSize(10);
	font.setWeight(QFont::DemiBold);
	font.setLetterSpacing(QFont::AbsoluteSpacing, 1.25);
	p.setFont(font);
	p.setPen(QColor(255, 255, 255, 188));
	p.drawText(QRectF(textLeft, r.top() + 15., std::max(10., textRight - textLeft), 15.),
		Qt::AlignLeft | Qt::AlignVCenter, u"MAWGRAM SUPPORTER GIFT"_q);

	font = p.font();
	font.setPixelSize(21);
	font.setLetterSpacing(QFont::AbsoluteSpacing, 0.);
	font.setWeight(QFont::DemiBold);
	p.setFont(font);
	p.setPen(Qt::white);
	const auto title = QFontMetricsF(font).elidedText(
		u"MawGram Supporter Gift"_q, Qt::ElideRight, std::max(10., textRight - textLeft));
	p.drawText(QRectF(textLeft, r.top() + 35., std::max(10., textRight - textLeft), 30.),
		Qt::AlignLeft | Qt::AlignVCenter, title);

	font = p.font();
	font.setPixelSize(12);
	font.setWeight(QFont::Normal);
	p.setFont(font);
	p.setPen(QColor(255, 255, 255, 205));
	const auto note = _gift.message.isEmpty()
		? u"Котик Комару • подарок от команды MawGram"_q
		: _gift.message;
	const auto elidedNote = QFontMetricsF(font).elidedText(
		note, Qt::ElideRight, std::max(10., r.right() - 18. - textLeft));
	p.drawText(QRectF(textLeft, r.top() + 71., std::max(10., r.right() - 18. - textLeft), 22.),
		Qt::AlignLeft | Qt::AlignVCenter, elidedNote);

	// Right-side number pill.
	const auto pill = QRectF(r.right() - 18. - pillWidth, r.top() + 26., pillWidth, 33.);
	p.setPen(QPen(QColor(255, 241, 198), 1.2));
	p.setBrush(QColor(255, 255, 255, 34));
	p.drawRoundedRect(pill, 16.5, 16.5);
	font = p.font();
	font.setPixelSize(16);
	font.setWeight(QFont::DemiBold);
	p.setFont(font);
	p.setPen(QColor(255, 248, 221));
	p.drawText(pill, Qt::AlignCenter, u"#"_q + QString::number(_gift.number).rightJustified(4, u'0'));

	// Small caption under number.
	font = p.font();
	font.setPixelSize(9);
	font.setWeight(QFont::DemiBold);
	font.setLetterSpacing(QFont::AbsoluteSpacing, 1.0);
	p.setFont(font);
	p.setPen(QColor(255, 255, 255, 170));
	p.drawText(QRectF(pill.left(), r.top() + 72., pill.width(), 16.), Qt::AlignCenter, tier.toUpper());
}

void ShowSupporterModerationDialog(
	QWidget *parent,
	uint64 issuerId,
	uint64 targetUserId) {
	auto dialog = QDialog(parent);
	dialog.setWindowTitle(u"Модерация MawGram"_q);
	dialog.setMinimumWidth(420);
	auto layout = new QVBoxLayout(&dialog);
	layout->setSpacing(10);
	layout->addWidget(new QLabel(u"Telegram ID пользователя:"_q, &dialog));
	auto target = new QLineEdit(QString::number(targetUserId), &dialog);
	target->setPlaceholderText(u"Например, 123456789"_q);
	layout->addWidget(target);
	layout->addWidget(new QLabel(u"Действие:"_q, &dialog));
	auto action = new QComboBox(&dialog);
	action->addItem(u"Забанить в клиенте MawGram"_q, true);
	action->addItem(u"Разбанить в клиенте MawGram"_q, false);
	layout->addWidget(action);
	layout->addWidget(new QLabel(u"Причина (необязательно):"_q, &dialog));
	auto reason = new QLineEdit(&dialog);
	reason->setMaxLength(200);
	reason->setPlaceholderText(u"Например: нарушение правил"_q);
	layout->addWidget(reason);
	layout->addWidget(new QLabel(
		u"Это бан только в клиенте MawGram, не блокировка Telegram."_q,
		&dialog));
	auto buttons = new QDialogButtonBox(
		QDialogButtonBox::Ok | QDialogButtonBox::Cancel,
		&dialog);
	QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
	QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
	layout->addWidget(buttons);

	while (dialog.exec() == QDialog::Accepted) {
		auto ok = false;
		const auto userId = target->text().trimmed().toULongLong(&ok);
		if (!ok || !userId) {
			QMessageBox::warning(
				&dialog,
				u"Неверный ID"_q,
				u"Введите числовой Telegram ID пользователя."_q);
			continue;
		}
		const auto banned = action->currentData().toBool();
		const auto note = reason->text().trimmed();
		auto guard = QPointer<QWidget>(parent);
		Extera::SupporterGifts::SetBanned(
			issuerId,
			userId,
			banned,
			note,
			[guard](bool success, const QString &result) {
				if (!guard) {
					return;
				}
				if (success) {
					QMessageBox::information(
						guard,
						u"Модерация MawGram"_q,
						result);
				} else {
					QMessageBox::warning(
						guard,
						u"Не удалось изменить статус"_q,
						result);
				}
			});
		return;
	}
}

} // namespace Info::PeerGifts
