#include "extera/maw_music_island.h"

#include "extera/extera_config.h"
#include "extera/maw_glass.h"
#include "extera/maw_motion.h"
#include "core/application.h"
#include "data/data_document.h"
#include "data/data_document_media.h"
#include "data/data_file_origin.h"
#include "data/data_session.h"
#include "history/history.h"
#include "history/history_item.h"
#include "main/main_session.h"
#include "media/audio/media_audio.h"
#include "media/player/media_player_instance.h"
#include "styles/style_chat.h"
#include "styles/style_info.h"
#include "styles/style_menu_icons.h"
#include "ui/effects/animations.h"
#include "ui/painter.h"
#include "ui/style/style_core.h"
#include "ui/widgets/popup_menu.h"
#include "window/themes/window_theme.h"
#include "window/window_controller.h"
#include "window/window_session_controller.h"

#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QPointer>
#include <QtCore/QRegularExpression>
#include <QtCore/QUrl>
#include <QtCore/QUrlQuery>
#include <QtGui/QColor>
#include <QtGui/QFont>
#include <QtGui/QFontMetricsF>
#include <QtGui/QLinearGradient>
#include <QtGui/QMouseEvent>
#include <QtGui/QPainter>
#include <QtGui/QPainterPath>
#include <QtGui/QRadialGradient>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkReply>
#include <QtNetwork/QNetworkRequest>
#include <QtSvg/QSvgRenderer>
#include <QtWidgets/QApplication>
#include <QtWidgets/QWidget>

#include <algorithm>
#include <cmath>
#include <memory>
#include <unordered_map>
#include <vector>

namespace Maw::MusicIsland {
namespace {

constexpr auto kAudioType = AudioMsgId::Type::Song;
constexpr auto kMaxLyricsCache = 64;
constexpr auto kInstrumentalGapMs = crl::time(3500);

[[nodiscard]] int S(int px) {
	return style::ConvertScale(px);
}

[[nodiscard]] float64 Clamp01(float64 v) {
	return std::clamp(v, 0., 1.);
}

[[nodiscard]] QColor WithAlpha(QColor c, int a) {
	c.setAlpha(std::clamp(a, 0, 255));
	return c;
}

[[nodiscard]] QColor Blend(const QColor &a, const QColor &b, float64 t) {
	const auto k = Clamp01(t);
	return QColor(
		int(std::round(a.red() + (b.red() - a.red()) * k)),
		int(std::round(a.green() + (b.green() - a.green()) * k)),
		int(std::round(a.blue() + (b.blue() - a.blue()) * k)),
		int(std::round(a.alpha() + (b.alpha() - a.alpha()) * k)));
}

void DrawMusicNoteSvg(
		QPainter &p,
		const QPointF &center,
		int sizePx,
		const QColor &color) {
	if (sizePx <= 0 || color.alpha() <= 0) {
		return;
	}
	const auto dpr = p.device() ? p.device()->devicePixelRatioF() : 1.;
	const auto pixPx = std::max(1, int(std::round(sizePx * dpr)));
	const auto key = (uint64_t(pixPx & 0xFFFF) << 32)
		| uint64_t(color.rgb() & 0x00FFFFFF);

	static std::unordered_map<uint64_t, QPixmap> cache;
	if (cache.size() > 64) {
		cache.clear();
	}
	auto it = cache.find(key);
	if (it == cache.end()) {
		const auto hex = color.name(QColor::HexRgb).toLatin1();
		const auto svg = QByteArray(
			"<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 24 24\">"
			"<path fill=\"")
			+ hex
			+ "\" d=\"M12 3.5v10.2a3.4 3.4 0 1 0 2 3.1V8.2l5-1.3v4.8a3.4 3.4 0 1 0 2 3.1V4.5a1.2 1.2 0 0 0-1.5-1.16l-6.6 1.72A1.2 1.2 0 0 0 12 6.22V3.5Z\"/>"
			"</svg>";
		QPixmap pm(pixPx, pixPx);
		pm.fill(Qt::transparent);
		{
			QPainter sp(&pm);
			sp.setRenderHint(QPainter::Antialiasing, true);
			sp.setRenderHint(QPainter::SmoothPixmapTransform, true);
			QSvgRenderer(svg).render(&sp, QRectF(0., 0., pixPx, pixPx));
		}
		pm.setDevicePixelRatio(dpr);
		it = cache.emplace(key, std::move(pm)).first;
	}
	p.save();
	p.setOpacity(p.opacity() * (color.alpha() / 255.));
	p.setRenderHint(QPainter::SmoothPixmapTransform, true);
	p.drawPixmap(
		QPointF(center.x() - sizePx * 0.5, center.y() - sizePx * 0.5),
		it->second);
	p.restore();
}

struct LyricLine {
	crl::time time = -1;
	QString text;
};

enum class LyricsState {
	None,
	Loading,
	Synced,
	Plain,
};

struct CachedLyrics {
	LyricsState state = LyricsState::None;
	std::vector<LyricLine> lines;
};

[[nodiscard]] std::unordered_map<DocumentId, CachedLyrics> &LyricsCache() {
	static auto cache = std::unordered_map<DocumentId, CachedLyrics>();
	return cache;
}

[[nodiscard]] QNetworkAccessManager *SharedNetworkManager() {
	static auto manager = std::unique_ptr<QNetworkAccessManager>();
	if (!manager) {
		manager = std::make_unique<QNetworkAccessManager>();
	}
	return manager.get();
}

[[nodiscard]] std::vector<LyricLine> ParseSyncedLyrics(const QString &text) {
	static const auto re = QRegularExpression(
		u"^\\[(\\d+):(\\d+(?:\\.\\d+)?)\\]\\s*(.*)$"_q);
	auto result = std::vector<LyricLine>();
	for (const auto &rawLine : text.split('\n')) {
		const auto match = re.match(rawLine.trimmed());
		if (!match.hasMatch()) {
			continue;
		}
		result.push_back({
			.time = match.captured(1).toInt() * crl::time(60000)
				+ crl::time(match.captured(2).toDouble() * 1000.),
			.text = match.captured(3).trimmed(),
		});
	}
	return result;
}

[[nodiscard]] QString CleanTrackName(QString text) {
	static const auto brackets = QRegularExpression(
		u"\\s*[\\(\\[\\{][^\\)\\]\\}]*[\\)\\]\\}]"_q);
	static const auto feat = QRegularExpression(
		u"\\s+(feat\\.?|ft\\.?|featuring)\\s+.*$"_q,
		QRegularExpression::CaseInsensitiveOption);
	static const auto extra = QRegularExpression(
		u"\\s*-\\s*(official|lyrics?|audio|video|remaster).*$"_q,
		QRegularExpression::CaseInsensitiveOption);
	text.replace(brackets, QString());
	text.replace(feat, QString());
	text.replace(extra, QString());
	return text.trimmed();
}

// Fast 3-pass box blur on small RGBA album art for lush ambient wallpaper.
[[nodiscard]] std::pair<QImage, bool> BuildAmbientBackdrop(const QImage &cover) {
	if (cover.isNull()) {
		return { QImage(), false };
	}
	constexpr auto kSize = 72;
	QImage img = cover
		.scaled(kSize, kSize, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
		.convertToFormat(QImage::Format_ARGB32);

	double totalLum = 0.;
	const double pixelCount = double(img.width() * img.height());
	for (int y = 0; y < img.height(); ++y) {
		auto *row = reinterpret_cast<QRgb*>(img.scanLine(y));
		for (int x = 0; x < img.width(); ++x) {
			QColor c = QColor::fromRgba(row[x]);
			int h = 0, s = 0, l = 0;
			c.getHsl(&h, &s, &l);
			if (h >= 0) {
				s = std::min(255, int(s * 1.35 + 14));
			}
			l = std::clamp(l, 16, 242);
			c.setHsl(h, s, l, 255);
			row[x] = c.rgba();
			totalLum += 0.299 * c.red() + 0.587 * c.green() + 0.114 * c.blue();
		}
	}
	const bool isLight = (pixelCount > 0.) && ((totalLum / pixelCount) > 152.);

	constexpr auto kRadius = 6;
	QImage tmp(img.size(), QImage::Format_ARGB32);
	const int w = img.width();
	const int h = img.height();
	for (int pass = 0; pass < 3; ++pass) {
		for (int y = 0; y < h; ++y) {
			const auto *src = reinterpret_cast<const QRgb*>(img.constScanLine(y));
			auto *dst = reinterpret_cast<QRgb*>(tmp.scanLine(y));
			for (int x = 0; x < w; ++x) {
				int r = 0, g = 0, b = 0, cnt = 0;
				const int x0 = std::max(0, x - kRadius);
				const int x1 = std::min(w - 1, x + kRadius);
				for (int ix = x0; ix <= x1; ++ix) {
					r += qRed(src[ix]);
					g += qGreen(src[ix]);
					b += qBlue(src[ix]);
					++cnt;
				}
				dst[x] = qRgba(r / cnt, g / cnt, b / cnt, 255);
			}
		}
		for (int y = 0; y < h; ++y) {
			auto *dst = reinterpret_cast<QRgb*>(img.scanLine(y));
			const int y0 = std::max(0, y - kRadius);
			const int y1 = std::min(h - 1, y + kRadius);
			for (int x = 0; x < w; ++x) {
				int r = 0, g = 0, b = 0, cnt = 0;
				for (int iy = y0; iy <= y1; ++iy) {
					const auto px = reinterpret_cast<const QRgb*>(tmp.constScanLine(iy))[x];
					r += qRed(px);
					g += qGreen(px);
					b += qBlue(px);
					++cnt;
				}
				dst[x] = qRgba(r / cnt, g / cnt, b / cnt, 255);
			}
		}
	}
	return { img, isLight };
}

void DrawRoundedCover(
		QPainter &p,
		const QRectF &rect,
		qreal radius,
		const QPixmap &cover,
		const QColor &placeholderBg,
		const QColor &iconColor) {
	p.save();
	QPainterPath clip;
	clip.addRoundedRect(rect, radius, radius);
	p.setClipPath(clip, Qt::IntersectClip);
	if (!cover.isNull()) {
		p.setRenderHint(QPainter::SmoothPixmapTransform, true);
		const auto srcSize = cover.size();
		const auto scale = std::max(
			rect.width() / std::max(1, srcSize.width()),
			rect.height() / std::max(1, srcSize.height()));
		const auto drawW = srcSize.width() * scale;
		const auto drawH = srcSize.height() * scale;
		const auto drawRect = QRectF(
			rect.center().x() - drawW * 0.5,
			rect.center().y() - drawH * 0.5,
			drawW,
			drawH);
		p.drawPixmap(drawRect, cover, QRectF(cover.rect()));
	} else {
		p.setPen(Qt::NoPen);
		p.setBrush(placeholderBg);
		p.drawRect(rect);
		const auto iconSz = std::max(10, int(rect.width() * 0.58));
		DrawMusicNoteSvg(p, rect.center(), iconSz, iconColor);
	}
	p.restore();
}

void DrawMiniEqualizer(
		QPainter &p,
		const QPointF &center,
		qreal maxH,
		float64 phaseSec,
		bool playing,
		const QColor &color) {
	p.save();
	p.setPen(Qt::NoPen);
	p.setBrush(color);
	const qreal barW = std::max(1.8, maxH * 0.17);
	const qreal gap = barW * 1.45;
	constexpr float64 kFreqs[3] = { 5.4, 7.1, 6.2 };
	constexpr float64 kPhase[3] = { 0.0, 1.4, 2.7 };
	for (int i = 0; i < 3; ++i) {
		const auto amp = playing
			? (0.28 + 0.72 * (0.5 + 0.5 * std::sin(phaseSec * kFreqs[i] + kPhase[i])))
			: 0.25;
		const auto h = maxH * amp;
		const auto x = center.x() + (i - 1) * gap - barW * 0.5;
		const auto y = center.y() - h * 0.5;
		p.drawRoundedRect(QRectF(x, y, barW, h), barW * 0.5, barW * 0.5);
	}
	p.restore();
}

void DrawPulsingDots(
		QPainter &p,
		const QPointF &center,
		qreal dotR,
		qreal spacing,
		float64 phaseSec,
		const QColor &baseColor) {
	p.save();
	p.setPen(Qt::NoPen);
	for (int i = 0; i < 3; ++i) {
		const auto wave = 0.5 + 0.5 * std::sin(phaseSec * 3.4 - i * 0.85);
		const auto r = dotR * (0.75 + 0.30 * wave);
		const auto alpha = int(baseColor.alpha() * (0.30 + 0.70 * wave));
		const auto x = center.x() + (i - 1) * spacing;
		const auto y = center.y() - dotR * 0.25 * wave;
		p.setBrush(WithAlpha(baseColor, alpha));
		p.drawEllipse(QPointF(x, y), r, r);
	}
	p.restore();
}

void DrawKaraokeText(
		QPainter &p,
		const QRectF &rect,
		const QString &text,
		const QFont &font,
		float64 progress,
		const QColor &brightColor,
		const QColor &dimColor,
		int align) {
	p.save();
	p.setFont(font);
	const auto fm = QFontMetricsF(font);
	const auto textW = std::max(1., fm.horizontalAdvance(text));
	qreal startX = rect.left();
	if (align & Qt::AlignHCenter) {
		startX = rect.center().x() - textW * 0.5;
	} else if (align & Qt::AlignRight) {
		startX = rect.right() - textW;
	}
	const auto prog = Clamp01(progress);
	if (prog <= 0.002) {
		p.setPen(dimColor);
		p.drawText(rect, align, text);
	} else if (prog >= 0.998) {
		p.setPen(brightColor);
		p.drawText(rect, align, text);
	} else {
		const auto feather = 0.14;
		const auto s1 = Clamp01(prog - feather);
		const auto s2 = Clamp01(prog + feather);
		QLinearGradient grad(startX, 0., startX + textW, 0.);
		grad.setColorAt(0., brightColor);
		grad.setColorAt(s1, brightColor);
		grad.setColorAt(s2, dimColor);
		grad.setColorAt(1., dimColor);
		p.setPen(QPen(QBrush(grad), 0.));
		p.drawText(rect, align, text);
	}
	p.restore();
}

// ============================================================================
// Shared Track + Lyrics Wallpaper State
// ============================================================================
struct WallpaperLayoutLine {
	int index = -1;
	QString text;
	qreal top = 0.;
	qreal height = 0.;
	bool empty = false;
};

struct SharedState {
	DocumentId docId = 0;
	FullMsgId contextId;
	QString title;
	QString artist;
	QPixmap cover;
	QImage ambientBackdrop;
	bool backdropIsLight = false;
	bool active = false;
	bool playing = false;
	bool hasPrevious = false;
	bool hasNext = false;
	crl::time durationMs = 0;

	// Monotonic drift-smoothed clock
	float64 reportedMs = 0.;
	float64 smoothMs = 0.;
	crl::time lastTickMs = 0;
	bool clockInitialized = false;

	LyricsState lyricsState = LyricsState::None;
	std::vector<LyricLine> lyrics;

	// Lyrics Wallpaper mode (painted directly behind chat messages!)
	bool wallpaperEnabled = false;
	Ui::Animations::Simple wallpaperFadeAnim;
	float64 phaseSec = 0.;
	float64 wpScroll = 0.;
	float64 wpTargetScroll = 0.;
	std::vector<WallpaperLayoutLine> wpLines;
	qreal wpTotalHeight = 0.;
	int wpLayoutWidth = 0;
	DocumentId wpLayoutDocId = 0;
	LyricsState wpLayoutState = LyricsState::None;
	int wpLayoutCount = 0;
	std::vector<QPointer<QWidget>> wallpaperTargets;

	void registerTarget(QWidget *w) {
		if (!w) {
			return;
		}
		for (const auto &existing : wallpaperTargets) {
			if (existing == w) {
				return;
			}
		}
		wallpaperTargets.push_back(w);
	}

	void repaintTargets() {
		wallpaperTargets.erase(
			std::remove_if(
				wallpaperTargets.begin(),
				wallpaperTargets.end(),
				[](const QPointer<QWidget> &w) { return !w; }),
			wallpaperTargets.end());
		for (const auto &w : wallpaperTargets) {
			if (w && w->isVisible()) {
				w->update();
			}
		}
	}

	void setWallpaperEnabled(bool value) {
		if (wallpaperEnabled == value) {
			return;
		}
		wallpaperEnabled = value;
		const auto from = wallpaperFadeAnim.value(value ? 0. : 1.);
		wallpaperFadeAnim.start(
			[this] { repaintTargets(); },
			from,
			value ? 1. : 0.,
			Maw::Motion::Enabled() ? (value ? 420 : 300) : 1,
			anim::easeOutCubic);
		for (auto *top : QApplication::topLevelWidgets()) {
			if (top && top->isVisible()) {
				top->update();
				for (auto *child : top->findChildren<QWidget*>()) {
					if (child && child->isVisible()) {
						child->update();
					}
				}
			}
		}
		repaintTargets();
	}

	[[nodiscard]] float64 wallpaperAlpha() const {
		return Clamp01(wallpaperFadeAnim.value(wallpaperEnabled ? 1. : 0.));
	}

	void syncReportedTime(crl::time posMs, bool isPlaying) {
		const auto now = crl::now();
		reportedMs = float64(std::max<crl::time>(0, posMs));
		if (!clockInitialized) {
			smoothMs = reportedMs;
			lastTickMs = now;
			clockInitialized = true;
			return;
		}
		const auto diff = reportedMs - smoothMs;
		if (std::abs(diff) >= 420. || !isPlaying) {
			smoothMs = reportedMs;
		}
		lastTickMs = now;
	}

	void advanceClock(float64 dtSec) {
		const auto now = crl::now();
		if (!clockInitialized) {
			lastTickMs = now;
			return;
		}
		const auto dtMs = std::clamp(float64(now - lastTickMs), 0., 64.);
		lastTickMs = now;
		phaseSec += dtSec;
		if (!playing) {
			return;
		}
		const auto drift = reportedMs - smoothMs;
		const auto rate = std::clamp(1.0 + drift * 0.0022, 0.92, 1.08);
		smoothMs += dtMs * rate;
		if (durationMs > 0 && smoothMs > float64(durationMs)) {
			smoothMs = float64(durationMs);
		}
	}

	[[nodiscard]] crl::time currentTimeMs() const {
		return crl::time(std::max(0., smoothMs));
	}

	[[nodiscard]] int activeLineIndex() const {
		if (lyricsState != LyricsState::Synced || lyrics.empty()) {
			return -1;
		}
		const auto t = currentTimeMs();
		int idx = -1;
		for (int i = 0; i < int(lyrics.size()); ++i) {
			if (lyrics[i].time <= t) {
				idx = i;
			} else {
				break;
			}
		}
		return idx;
	}

	[[nodiscard]] bool isInstrumentalNow() const {
		if (lyricsState != LyricsState::Synced || lyrics.empty()) {
			return false;
		}
		const auto idx = activeLineIndex();
		if (idx < 0) {
			return lyrics[0].time >= kInstrumentalGapMs;
		}
		return lyrics[idx].text.isEmpty();
	}

	[[nodiscard]] float64 lineProgress(int idx) const {
		if (idx < 0 || idx >= int(lyrics.size())) {
			return 0.;
		}
		const auto start = float64(lyrics[idx].time);
		const auto end = (idx + 1 < int(lyrics.size()))
			? float64(lyrics[idx + 1].time)
			: float64(std::max(durationMs, lyrics[idx].time + crl::time(4000)));
		const auto span = std::max(600., end - start);
		return Clamp01((smoothMs - start) / span);
	}

	void ensureWallpaperLayout(int vpW, int vpH, const QFont &syncedFont, const QFont &plainFont) {
		const auto isSynced = (lyricsState == LyricsState::Synced);
		if (wpLayoutWidth == vpW
			&& wpLayoutDocId == docId
			&& wpLayoutState == lyricsState
			&& wpLayoutCount == int(lyrics.size())) {
			return;
		}
		wpLayoutWidth = vpW;
		wpLayoutDocId = docId;
		wpLayoutState = lyricsState;
		wpLayoutCount = int(lyrics.size());

		wpLines.clear();
		wpTotalHeight = 0.;
		if (lyrics.empty()) {
			return;
		}
		const auto &font = isSynced ? syncedFont : plainFont;
		const auto fm = QFontMetricsF(font);
		const auto maxTextW = std::max(140., double(vpW - S(24)));
		qreal y = isSynced ? vpH * 0.22 : S(32);
		const auto lineGap = isSynced ? S(26) : S(16);

		for (int i = 0; i < int(lyrics.size()); ++i) {
			const auto &line = lyrics[i];
			if (line.text.isEmpty()) {
				wpLines.push_back({
					.index = i,
					.text = QString(),
					.top = y,
					.height = qreal(S(32)),
					.empty = true,
				});
				y += S(32) + lineGap * 0.6;
				continue;
			}
			const auto br = fm.boundingRect(
				QRectF(0., 0., maxTextW, 2000.),
				Qt::AlignHCenter | Qt::TextWordWrap,
				line.text);
			const auto h = std::max(fm.height() * 1.15, br.height() + S(6));
			wpLines.push_back({
				.index = i,
				.text = line.text,
				.top = y,
				.height = h,
				.empty = false,
			});
			y += h + lineGap;
		}
		wpTotalHeight = y + vpH * 0.42;
	}
};

[[nodiscard]] SharedState &GlobalState() {
	static SharedState state;
	return state;
}

QPointer<Widget> &ActiveIslandWidget() {
	static QPointer<Widget> instance;
	return instance;
}

} // namespace

// ============================================================================
// Lyrics Wallpaper Renderer (called directly inside SectionWidget::PaintBackground)
// ============================================================================
bool IsLyricsWallpaperActive() {
	const auto &st = GlobalState();
	return st.wallpaperEnabled || st.wallpaperAlpha() > 0.002;
}

void PaintAmbientBackdropSlice(
		QPainter &p,
		const QWidget *widget,
		const QRect &rect,
		bool blurred) {
	auto &st = GlobalState();
	const auto alpha = st.wallpaperAlpha();
	if (alpha <= 0.002 || !widget || rect.isEmpty()) {
		return;
	}
	st.registerTarget(const_cast<QWidget*>(widget));

	const auto topLevel = widget->window();
	const auto winSize = topLevel ? topLevel->size() : widget->size();
	if (winSize.isEmpty()) {
		return;
	}
	const auto origin = topLevel
		? widget->mapTo(topLevel, rect.topLeft())
		: rect.topLeft();

	p.save();
	p.setClipRect(rect, Qt::IntersectClip);
	p.setOpacity(p.opacity() * alpha);
	p.translate(rect.topLeft() - origin);

	const auto winRect = QRect(QPoint(0, 0), winSize);
	p.save();
	if (!st.ambientBackdrop.isNull()) {
		p.setRenderHint(QPainter::SmoothPixmapTransform, true);
		const auto cx = winSize.width() * 0.5;
		const auto cy = winSize.height() * 0.5;
		const auto scale = 1.24 + 0.04 * std::sin(st.phaseSec * 0.19);
		const auto dx = std::sin(st.phaseSec * 0.14) * winSize.width() * 0.03;
		const auto dy = std::cos(st.phaseSec * 0.11) * winSize.height() * 0.03;
		p.translate(cx + dx, cy + dy);
		p.rotate(std::sin(st.phaseSec * 0.08) * 5.5);
		p.scale(scale, scale);
		p.drawImage(
			QRectF(-cx, -cy, winSize.width(), winSize.height()),
			st.ambientBackdrop);
	} else {
		const auto accent = Maw::Glass::AccentColor();
		const auto c1 = Blend(QColor(14, 14, 20), accent, 0.45);
		const auto c2 = Blend(QColor(10, 10, 14), accent, 0.16);
		QLinearGradient bg(0., 0., winSize.width(), winSize.height());
		bg.setColorAt(0., c1);
		bg.setColorAt(1., c2);
		p.fillRect(winRect, bg);
	}
	p.restore();

	const auto isLightBg = !st.ambientBackdrop.isNull()
		? st.backdropIsLight
		: !Window::Theme::IsNightMode();

	if (isLightBg) {
		p.fillRect(winRect, QColor(250, 250, 252, blurred ? 96 : 76));
		QRadialGradient vig(
			QPointF(winSize.width() * 0.5, winSize.height() * 0.5),
			std::hypot(winSize.width(), winSize.height()) * 0.68);
		vig.setColorAt(0., QColor(255, 255, 255, 0));
		vig.setColorAt(1., QColor(0, 0, 0, 32));
		p.fillRect(winRect, vig);
	} else {
		p.fillRect(winRect, QColor(8, 8, 12, blurred ? 136 : 118));
		QRadialGradient vig(
			QPointF(winSize.width() * 0.5, winSize.height() * 0.5),
			std::hypot(winSize.width(), winSize.height()) * 0.64);
		vig.setColorAt(0., QColor(0, 0, 0, 0));
		vig.setColorAt(1., QColor(0, 0, 0, 108));
		p.fillRect(winRect, vig);
	}
	p.restore();
}

void PaintLyricsWallpaper(QPainter &p, QWidget *widget, const QRect &clip) {
	auto &st = GlobalState();
	const auto alpha = st.wallpaperAlpha();
	if (alpha <= 0.002 || !widget) {
		return;
	}
	st.registerTarget(widget);

	const auto r = widget->rect();
	if (r.isEmpty()) {
		return;
	}

	// 1. Unified window-aligned ambient backdrop (matches sidebars & panels seamlessly!)
	PaintAmbientBackdropSlice(p, widget, clip, false);

	const auto isLightBg = !st.ambientBackdrop.isNull()
		? st.backdropIsLight
		: !Window::Theme::IsNightMode();
	const auto inkBase = isLightBg ? QColor(18, 18, 22) : QColor(255, 255, 255);

	p.save();
	p.setClipRect(clip);
	p.setOpacity(alpha);

	// 2. Synced / plain karaoke lyrics right behind the chat messages
	const auto padX = std::max(S(36), int(r.width() * 0.08));
	const auto topY = st::topBarHeight + S(18);
	const auto bottomY = r.height() - S(72);
	const auto vp = QRect(
		padX,
		topY,
		std::max(S(160), r.width() - padX * 2),
		std::max(S(140), bottomY - topY));

	const auto baseFamily = style::font(S(14), 0, 0)->f.family();
	QFont syncedFont(baseFamily);
	syncedFont.setPixelSize(S(30));
	syncedFont.setWeight(QFont::Bold);

	QFont plainFont(baseFamily);
	plainFont.setPixelSize(S(21));
	plainFont.setWeight(QFont::DemiBold);

	st.ensureWallpaperLayout(vp.width(), vp.height(), syncedFont, plainFont);

	if (!st.lyrics.empty()) {
		const auto dpr = widget->devicePixelRatioF();
		QPixmap layer(
			int(std::ceil(vp.width() * dpr)),
			int(std::ceil(vp.height() * dpr)));
		layer.setDevicePixelRatio(dpr);
		layer.fill(Qt::transparent);

		{
			QPainter lp(&layer);
			lp.setRenderHint(QPainter::Antialiasing, true);
			lp.setRenderHint(QPainter::TextAntialiasing, true);

			const auto isSynced = (st.lyricsState == LyricsState::Synced);
			const auto activeIdx = isSynced ? st.activeLineIndex() : -1;

			if (isSynced && activeIdx < 0 && st.isInstrumentalNow()) {
				DrawPulsingDots(
					lp,
					QPointF(vp.width() * 0.5, vp.height() * 0.24),
					S(5),
					S(16),
					st.phaseSec,
					WithAlpha(inkBase, 210));
			}

			for (const auto &entry : st.wpLines) {
				const auto y = entry.top - st.wpScroll;
				if (y + entry.height < -S(60) || y > vp.height() + S(60)) {
					continue;
				}
				const auto isActive = isSynced && (entry.index == activeIdx);
				const auto isPast = isSynced && (activeIdx >= 0 && entry.index < activeIdx);
				const auto lineRect = QRectF(S(12), y, vp.width() - S(24), entry.height);

				if (entry.empty) {
					if (isActive) {
						DrawPulsingDots(
							lp,
							QPointF(vp.width() * 0.5, y + entry.height * 0.5),
							S(5),
							S(16),
							st.phaseSec,
							WithAlpha(inkBase, 210));
					}
					continue;
				}

				if (!isSynced) {
					lp.setFont(plainFont);
					lp.setPen(WithAlpha(inkBase, 175));
					lp.drawText(
						lineRect,
						Qt::AlignHCenter | Qt::AlignVCenter | Qt::TextWordWrap,
						entry.text);
				} else if (isActive) {
					const auto prog = st.lineProgress(entry.index);
					DrawKaraokeText(
						lp,
						lineRect,
						entry.text,
						syncedFont,
						prog,
						WithAlpha(inkBase, 240),
						WithAlpha(inkBase, 118),
						Qt::AlignHCenter | Qt::AlignVCenter | Qt::TextWordWrap);
				} else {
					lp.setFont(syncedFont);
					lp.setPen(WithAlpha(inkBase, isPast ? 52 : 84));
					lp.drawText(
						lineRect,
						Qt::AlignHCenter | Qt::AlignVCenter | Qt::TextWordWrap,
						entry.text);
				}
			}

			// Soft top & bottom fade so lyrics dissolve behind top bar & compose bar
			lp.setCompositionMode(QPainter::CompositionMode_DestinationIn);
			QLinearGradient mask(0., 0., 0., vp.height());
			mask.setColorAt(0.0, QColor(0, 0, 0, 0));
			mask.setColorAt(0.14, QColor(0, 0, 0, 255));
			mask.setColorAt(0.84, QColor(0, 0, 0, 255));
			mask.setColorAt(1.0, QColor(0, 0, 0, 0));
			lp.fillRect(QRectF(0., 0., vp.width(), vp.height()), mask);
		}

		p.drawPixmap(vp.topLeft(), layer);
	}

	p.restore();
}

// ============================================================================
// Mini Music Island Widget (borderless inside chat top bar, click = lyrics wallpaper)
// ============================================================================
struct Widget::Impl {
	const not_null<Window::SessionController*> controller;
	Widget *owner = nullptr;

	QRect anchorArea;
	int anchorTopY = 0;

	Ui::Animations::Simple appearAnim;
	Ui::Animations::Simple lineCrossfadeAnim;

	int lastLineIdx = -1;
	QString prevLineText;
	QString currLineText;

	base::Timer frameTimer;
	crl::time lastFrameMs = 0;
	float64 smoothProg = 0.;

	std::shared_ptr<Data::DocumentMedia> coverMedia;
	QPointer<QNetworkReply> activeReply;
	int requestId = 0;
	base::unique_qptr<Ui::PopupMenu> contextMenu;

	rpl::event_stream<> layoutChanges;

	QFont compactFont;

	Impl(not_null<Window::SessionController*> c, Widget *w)
	: controller(c)
	, owner(w)
	, frameTimer([this] { onFrame(); }) {
		const auto baseFamily = style::font(S(13), 0, 0)->f.family();
		compactFont = QFont(baseFamily);
		compactFont.setPixelSize(S(13));
		compactFont.setWeight(QFont::Medium);
	}

	[[nodiscard]] bool hasSyncedLyrics() const {
		const auto &st = GlobalState();
		return st.lyricsState == LyricsState::Synced && !st.lyrics.empty();
	}

	void updateGeometryNow() {
		if (anchorArea.isEmpty()) {
			return;
		}
		const auto &st = GlobalState();
		const auto maxW = std::clamp(
			anchorArea.width() - S(300),
			S(150),
			S(420));
		const auto displayText = (hasSyncedLyrics() && !currLineText.isEmpty())
			? currLineText
			: st.title;
		const auto textW = int(std::ceil(
			QFontMetricsF(compactFont).horizontalAdvance(displayText)));
		const auto desiredW = S(22) + S(8) + textW + S(12) + S(18) + S(12);
		const auto w = std::clamp(desiredW, S(120), maxW);
		const auto h = S(32);

		const auto topBarH = (anchorTopY > 0) ? st::topBarHeight : S(48);
		const auto x = anchorArea.x() + (anchorArea.width() - w) / 2;
		const auto y = anchorArea.y() + (topBarH - h) / 2;
		owner->setGeometry(x, y, w, h);
	}

	void onFrame() {
		auto &st = GlobalState();
		const auto now = crl::now();
		const auto dt = std::clamp(float64(now - lastFrameMs) / 1000., 0.004, 0.05);
		lastFrameMs = now;
		st.advanceClock(dt);

		if (hasSyncedLyrics()) {
			const auto idx = st.activeLineIndex();
			if (idx != lastLineIdx) {
				prevLineText = currLineText;
				currLineText = (idx >= 0 && idx < int(st.lyrics.size()))
					? st.lyrics[idx].text
					: QString();
				lastLineIdx = idx;
				smoothProg = 0.;
				updateGeometryNow();
				lineCrossfadeAnim.start(
					[this] { owner->update(); },
					0.,
					1.,
					Maw::Motion::Enabled() ? 280 : 1,
					anim::easeOutCubic);
			}
			const auto targetProg = (idx >= 0) ? st.lineProgress(idx) : 0.;
			smoothProg += (targetProg - smoothProg) * (1. - std::exp(-dt * 14.));

			// Update smooth scroll for Lyrics Wallpaper
			if (st.wallpaperAlpha() > 0.002 && idx >= 0 && !st.wpLines.empty()) {
				for (const auto &entry : st.wpLines) {
					if (entry.index == idx) {
						const auto vpH = std::max(S(240), anchorArea.height() - st::topBarHeight - S(90));
						const auto anchorY = vpH * 0.36;
						const auto maxScroll = std::max<qreal>(0., st.wpTotalHeight - vpH * 0.50);
						st.wpTargetScroll = std::clamp<qreal>(
							entry.top + entry.height * 0.5 - anchorY,
							0.,
							maxScroll);
						break;
					}
				}
			}
		}

		if (st.wallpaperAlpha() > 0.002) {
			const auto diff = st.wpTargetScroll - st.wpScroll;
			if (std::abs(diff) > 0.25) {
				st.wpScroll += diff * (1. - std::exp(-dt * 8.0));
			} else {
				st.wpScroll = st.wpTargetScroll;
			}
			st.repaintTargets();
		}
		owner->update();
	}

	void syncFrameTimer() {
		const auto &st = GlobalState();
		const auto need = st.active && (st.playing || hasSyncedLyrics() || st.wallpaperAlpha() > 0.002);
		if (need && !frameTimer.isActive()) {
			lastFrameMs = crl::now();
			frameTimer.callEach(16);
		} else if (!need && frameTimer.isActive()) {
			frameTimer.cancel();
		}
	}

	void loadCover(DocumentData *doc) {
		auto &st = GlobalState();
		if (!doc) {
			st.cover = QPixmap();
			st.ambientBackdrop = QImage();
			return;
		}
		coverMedia = doc->createMediaView();
		coverMedia->thumbnailWanted(Data::FileOrigin(st.contextId));
		const auto applyImg = [&](const QImage &img) {
			if (img.isNull()) {
				return false;
			}
			st.cover = QPixmap::fromImage(img);
			auto [bg, isLight] = BuildAmbientBackdrop(img);
			st.ambientBackdrop = std::move(bg);
			st.backdropIsLight = isLight;
			st.repaintTargets();
			owner->update();
			return true;
		};
		if (const auto thumb = coverMedia->thumbnail()) {
			if (applyImg(thumb->original())) {
				return;
			}
		}
		if (const auto inlineThumb = coverMedia->thumbnailInline()) {
			if (applyImg(inlineThumb->original())) {
				return;
			}
		}
		st.cover = QPixmap();
		st.ambientBackdrop = QImage();
	}

	void finishLyrics(
			DocumentId docId,
			LyricsState state,
			std::vector<LyricLine> lines) {
		if (LyricsCache().size() >= kMaxLyricsCache) {
			LyricsCache().clear();
		}
		LyricsCache()[docId] = { .state = state, .lines = lines };
		auto &st = GlobalState();
		if (st.docId != docId) {
			return;
		}
		st.lyricsState = state;
		st.lyrics = std::move(lines);
		st.wpScroll = 0.;
		st.wpTargetScroll = 0.;
		lastLineIdx = -1;
		currLineText.clear();
		prevLineText.clear();
		smoothProg = 0.;
		updateGeometryNow();
		syncFrameTimer();
		st.repaintTargets();
		owner->update();
	}

	void startLyricsFetch(DocumentData *doc) {
		if (!doc) {
			return;
		}
		auto &st = GlobalState();
		const auto docId = doc->id;
		const auto it = LyricsCache().find(docId);
		if (it != LyricsCache().end()) {
			st.lyricsState = it->second.state;
			st.lyrics = it->second.lines;
			st.wpScroll = 0.;
			st.wpTargetScroll = 0.;
			lastLineIdx = -1;
			currLineText.clear();
			prevLineText.clear();
			smoothProg = 0.;
			updateGeometryNow();
			syncFrameTimer();
			st.repaintTargets();
			return;
		}
		if (const auto prev = base::take(activeReply)) {
			prev->abort();
		}
		const auto reqId = ++requestId;
		st.lyricsState = LyricsState::Loading;
		st.lyrics.clear();
		st.repaintTargets();

		const auto rawTitle = st.title.trimmed();
		const auto rawArtist = st.artist.trimmed();
		if (rawTitle.isEmpty()) {
			finishLyrics(docId, LyricsState::None, {});
			return;
		}

		const auto cleanTitle = CleanTrackName(rawTitle);
		const auto cleanArtist = CleanTrackName(rawArtist);
		const auto durationSec = int(st.durationMs / 1000);

		std::vector<std::pair<QUrl, bool>> urls;
		if (!rawArtist.isEmpty()) {
			QUrl u(u"https://lrclib.net/api/get"_q);
			QUrlQuery q;
			q.addQueryItem(u"track_name"_q, rawTitle);
			q.addQueryItem(u"artist_name"_q, rawArtist);
			if (durationSec > 0) {
				q.addQueryItem(u"duration"_q, QString::number(durationSec));
			}
			u.setQuery(q);
			urls.emplace_back(u, true);
		}
		{
			QUrl u(u"https://lrclib.net/api/search"_q);
			QUrlQuery q;
			q.addQueryItem(
				u"q"_q,
				rawArtist.isEmpty() ? rawTitle : (rawArtist + u" "_q + rawTitle));
			u.setQuery(q);
			urls.emplace_back(u, false);
		}
		if (cleanTitle != rawTitle || cleanArtist != rawArtist) {
			QUrl u(u"https://lrclib.net/api/search"_q);
			QUrlQuery q;
			q.addQueryItem(
				u"q"_q,
				cleanArtist.isEmpty()
					? cleanTitle
					: (cleanArtist + u" "_q + cleanTitle));
			u.setQuery(q);
			urls.emplace_back(u, false);
		}
		fetchLrclibStep(docId, reqId, std::move(urls), 0);
	}

	void fetchLrclibStep(
			DocumentId docId,
			int reqId,
			std::vector<std::pair<QUrl, bool>> urls,
			int index,
			int attempt = 0) {
		if (index >= int(urls.size())) {
			tryNetEase(docId, reqId);
			return;
		}
		QNetworkRequest request(urls[index].first);
		request.setHeader(QNetworkRequest::UserAgentHeader, u"MawGram"_q);
		const auto single = urls[index].second;
		if (const auto prev = base::take(activeReply)) {
			prev->abort();
		}
		const auto reply = SharedNetworkManager()->get(request);
		activeReply = reply;
		const auto weak = QPointer<Widget>(owner);
		QObject::connect(reply, &QNetworkReply::finished, reply, [=] {
			reply->deleteLater();
			if (!weak
				|| reqId != weak->_impl->requestId
				|| reply->error() == QNetworkReply::OperationCanceledError) {
				return;
			}
			if (weak->_impl->activeReply == reply) {
				weak->_impl->activeReply = nullptr;
			}
			const auto status = reply->attribute(
				QNetworkRequest::HttpStatusCodeAttribute).toInt();
			const auto failed = (status == 503 || status == 429 || status == 0)
				&& reply->error() != QNetworkReply::NoError;
			if (failed && attempt < 1) {
				crl::on_main(weak.data(), [=] {
					if (weak && reqId == weak->_impl->requestId) {
						weak->_impl->fetchLrclibStep(
							docId, reqId, urls, index, attempt + 1);
					}
				});
				return;
			}
			if (reply->error() == QNetworkReply::NoError) {
				const auto doc = QJsonDocument::fromJson(reply->readAll());
				const auto items = single
					? QJsonArray{ doc.object() }
					: doc.array();
				QString bestSynced;
				QString bestPlain;
				int bestDiff = 1000000;
				const auto targetSec = int(GlobalState().durationMs / 1000);
				for (const auto &entry : items) {
					const auto obj = entry.toObject();
					const auto synced = obj.value(u"syncedLyrics"_q).toString().trimmed();
					const auto plain = obj.value(u"plainLyrics"_q).toString().trimmed();
					const auto dur = int(obj.value(u"duration"_q).toDouble());
					const auto diff = (targetSec > 0 && dur > 0)
						? std::abs(dur - targetSec)
						: 0;
					if (!synced.isEmpty() && (bestSynced.isEmpty() || diff < bestDiff)) {
						bestSynced = synced;
						bestDiff = diff;
					} else if (bestSynced.isEmpty() && bestPlain.isEmpty() && !plain.isEmpty()) {
						bestPlain = plain;
					}
				}
				if (!bestSynced.isEmpty()) {
					auto parsed = ParseSyncedLyrics(bestSynced);
					if (!parsed.empty()) {
						weak->_impl->finishLyrics(
							docId,
							LyricsState::Synced,
							std::move(parsed));
						return;
					}
				}
				if (!bestPlain.isEmpty()) {
					auto lines = std::vector<LyricLine>();
					for (const auto &raw : bestPlain.split('\n')) {
						lines.push_back({ .time = -1, .text = raw.trimmed() });
					}
					weak->_impl->finishLyrics(
						docId,
						LyricsState::Plain,
						std::move(lines));
					return;
				}
			}
			weak->_impl->fetchLrclibStep(docId, reqId, urls, index + 1);
		});
	}

	void tryNetEase(DocumentId docId, int reqId) {
		const auto &st = GlobalState();
		const auto query = CleanTrackName(
			st.artist.isEmpty()
				? st.title
				: (st.artist + u" "_q + st.title));
		if (query.isEmpty()) {
			finishLyrics(docId, LyricsState::None, {});
			return;
		}
		QUrl u(u"https://music.163.com/api/search/get"_q);
		QUrlQuery q;
		q.addQueryItem(u"s"_q, query);
		q.addQueryItem(u"type"_q, u"1"_q);
		q.addQueryItem(u"limit"_q, u"5"_q);
		u.setQuery(q);
		QNetworkRequest request(u);
		request.setHeader(QNetworkRequest::UserAgentHeader, u"Mozilla/5.0"_q);
		const auto reply = SharedNetworkManager()->get(request);
		activeReply = reply;
		const auto weak = QPointer<Widget>(owner);
		QObject::connect(reply, &QNetworkReply::finished, reply, [=] {
			reply->deleteLater();
			if (!weak
				|| reqId != weak->_impl->requestId
				|| reply->error() == QNetworkReply::OperationCanceledError) {
				return;
			}
			if (weak->_impl->activeReply == reply) {
				weak->_impl->activeReply = nullptr;
			}
			if (reply->error() == QNetworkReply::NoError) {
				const auto songs = QJsonDocument::fromJson(reply->readAll())
					.object()
					.value(u"result"_q).toObject()
					.value(u"songs"_q).toArray();
				qint64 bestId = 0;
				int bestDiff = 1000000;
				const auto targetMs = int(GlobalState().durationMs);
				for (const auto &entry : songs) {
					const auto song = entry.toObject();
					const auto id = qint64(song.value(u"id"_q).toDouble());
					const auto dur = song.value(u"duration"_q).toInt();
					const auto diff = (targetMs > 0 && dur > 0)
						? std::abs(dur - targetMs)
						: 0;
					if (id > 0 && (bestId == 0 || diff < bestDiff)) {
						bestId = id;
						bestDiff = diff;
					}
				}
				if (bestId > 0) {
					weak->_impl->fetchNetEaseLyric(docId, reqId, bestId);
					return;
				}
			}
			weak->_impl->finishLyrics(docId, LyricsState::None, {});
		});
	}

	void fetchNetEaseLyric(DocumentId docId, int reqId, qint64 songId) {
		QUrl u(u"https://music.163.com/api/song/lyric"_q);
		QUrlQuery q;
		q.addQueryItem(u"id"_q, QString::number(songId));
		q.addQueryItem(u"lv"_q, u"1"_q);
		u.setQuery(q);
		QNetworkRequest request(u);
		request.setHeader(QNetworkRequest::UserAgentHeader, u"Mozilla/5.0"_q);
		const auto reply = SharedNetworkManager()->get(request);
		activeReply = reply;
		const auto weak = QPointer<Widget>(owner);
		QObject::connect(reply, &QNetworkReply::finished, reply, [=] {
			reply->deleteLater();
			if (!weak
				|| reqId != weak->_impl->requestId
				|| reply->error() == QNetworkReply::OperationCanceledError) {
				return;
			}
			if (weak->_impl->activeReply == reply) {
				weak->_impl->activeReply = nullptr;
			}
			if (reply->error() == QNetworkReply::NoError) {
				const auto lyric = QJsonDocument::fromJson(reply->readAll())
					.object()
					.value(u"lrc"_q).toObject()
					.value(u"lyric"_q).toString().trimmed();
				if (!lyric.isEmpty()) {
					auto parsed = ParseSyncedLyrics(lyric);
					if (!parsed.empty()) {
						weak->_impl->finishLyrics(
							docId,
							LyricsState::Synced,
							std::move(parsed));
						return;
					}
				}
			}
			weak->_impl->finishLyrics(docId, LyricsState::None, {});
		});
	}

	void syncFromPlayer(const Media::Player::TrackState &state) {
		auto &st = GlobalState();
		const auto enabled = Enabled();
		const auto audioId = state.id;
		const auto hasTrack = enabled
			&& audioId
			&& (audioId.type() == kAudioType)
			&& !Media::Player::IsStoppedOrStopping(state.state);

		if (!hasTrack) {
			if (st.active) {
				st.active = false;
				st.setWallpaperEnabled(false);
				syncFrameTimer();
				appearAnim.start(
					[this] {
						owner->update();
						if (!appearAnim.animating() && !GlobalState().active) {
							owner->hide();
							layoutChanges.fire({});
						}
					},
					appearAnim.value(1.),
					0.,
					Maw::Motion::Enabled() ? 220 : 1,
					anim::easeOutCubic);
			}
			return;
		}

		const auto doc = audioId.audio();
		const auto newDocId = doc ? doc->id : DocumentId(0);
		const auto trackChanged = (newDocId != st.docId)
			|| (audioId.contextId() != st.contextId);

		st.contextId = audioId.contextId();
		st.playing = !Media::Player::IsPausedOrPausing(state.state)
			&& !Media::Player::IsStoppedOrStopping(state.state);
		if (state.frequency > 0 && state.length > 0) {
			const auto durMs = crl::time(
				(int64(state.length) * 1000) / state.frequency);
			const auto posMs = crl::time(
				(int64(state.position) * 1000) / state.frequency);
			st.durationMs = durMs;
			if (trackChanged) {
				st.clockInitialized = false;
			}
			st.syncReportedTime(posMs, st.playing);
		}
		st.hasPrevious = Media::Player::instance()->previousAvailable(kAudioType);
		st.hasNext = Media::Player::instance()->nextAvailable(kAudioType);

		if (trackChanged) {
			st.docId = newDocId;
			QString title;
			QString artist;
			if (doc) {
				if (const auto song = doc->song()) {
					title = song->title.trimmed();
					artist = song->performer.trimmed();
				}
				if (title.isEmpty()) {
					title = doc->filename().trimmed();
					const auto dot = title.lastIndexOf('.');
					if (dot > 0) {
						title = title.left(dot);
					}
				}
			}
			st.title = title.isEmpty() ? u"Audio"_q : title;
			st.artist = artist;
			lastLineIdx = -1;
			currLineText.clear();
			prevLineText.clear();
			smoothProg = 0.;
			loadCover(doc);
			startLyricsFetch(doc);
			updateGeometryNow();
		} else if (st.cover.isNull() && coverMedia) {
			if (const auto thumb = coverMedia->thumbnail()) {
				const auto img = thumb->original();
				if (!img.isNull()) {
					st.cover = QPixmap::fromImage(img);
					auto [bg, isLight] = BuildAmbientBackdrop(img);
					st.ambientBackdrop = std::move(bg);
					st.backdropIsLight = isLight;
					st.repaintTargets();
				}
			}
		}

		if (!st.active) {
			st.active = true;
			updateGeometryNow();
			owner->show();
			owner->raise();
			appearAnim.start(
				[this] { owner->update(); },
				0.,
				1.,
				Maw::Motion::Enabled() ? 240 : 1,
				anim::easeOutCubic);
			layoutChanges.fire({});
		}
		syncFrameTimer();
		owner->update();
	}

	void showContextMenu(QPoint globalPos) {
		auto &st = GlobalState();
		contextMenu = base::make_unique_q<Ui::PopupMenu>(
			owner,
			st::popupMenuWithIcons);
		contextMenu->addAction(
			st.playing ? u"Пауза"_q : u"Воспроизвести"_q,
			[] { Media::Player::instance()->playPause(kAudioType); },
			&st::menuIconSoundSelect);
		if (st.hasPrevious) {
			contextMenu->addAction(
				u"Предыдущий трек"_q,
				[] { Media::Player::instance()->previous(kAudioType); },
				&st::menuIconSoundSelect);
		}
		if (st.hasNext) {
			contextMenu->addAction(
				u"Следующий трек"_q,
				[] { Media::Player::instance()->next(kAudioType); },
				&st::menuIconSoundSelect);
		}
		contextMenu->addAction(
			st.wallpaperEnabled
				? u"Выключить обои с текстом"_q
				: u"Включить обои с текстом"_q,
			[this] {
				auto &s = GlobalState();
				s.setWallpaperEnabled(!s.wallpaperEnabled);
				syncFrameTimer();
				owner->update();
			},
			&st::menuIconPhoto);
		if (st.contextId) {
			contextMenu->addAction(
				u"Перейти к сообщению"_q,
				[this] {
					if (const auto item = controller->session().data().message(
							GlobalState().contextId)) {
						controller->showMessage(item);
					}
				},
				&st::menuIconShowInChat);
		}
		contextMenu->addSeparator();
		contextMenu->addAction(
			u"Закрыть плеер"_q,
			[] { Media::Player::instance()->stop(kAudioType); },
			&st::menuIconCancel);
		contextMenu->popup(globalPos);
	}
};

bool Enabled() {
	return Extera::Bool(u"maw_music_island"_q);
}

void ShowOverlay(not_null<Window::SessionController*> controller) {
	if (auto island = ActiveIslandWidget()) {
		if (island->isActive()) {
			island->openExpandedPlayer();
		}
	}
}

Widget::Widget(
	QWidget *parent,
	not_null<Window::SessionController*> controller)
: Ui::RpWidget(parent)
, _impl(std::make_unique<Impl>(controller, this)) {
	ActiveIslandWidget() = this;
	setAttribute(Qt::WA_TranslucentBackground, true);
	setCursor(Qt::PointingHandCursor);
	hide();

	Media::Player::instance()->updatedNotifier(
	) | rpl::on_next([=](const Media::Player::TrackState &state) {
		if (state.id.type() == kAudioType) {
			_impl->syncFromPlayer(state);
		}
	}, lifetime());

	controller->session().downloaderTaskFinished(
	) | rpl::on_next([=] {
		auto &st = GlobalState();
		if (st.active && st.cover.isNull() && _impl->coverMedia) {
			if (const auto thumb = _impl->coverMedia->thumbnail()) {
				const auto img = thumb->original();
				if (!img.isNull()) {
					st.cover = QPixmap::fromImage(img);
					auto [bg, isLight] = BuildAmbientBackdrop(img);
					st.ambientBackdrop = std::move(bg);
					st.backdropIsLight = isLight;
					st.repaintTargets();
					update();
				}
			}
		}
	}, lifetime());

	Extera::Config::Instance().changes(
	) | rpl::on_next([=](const QString &key) {
		if (key == u"maw_music_island"_q) {
			_impl->syncFromPlayer(
				Media::Player::instance()->getState(kAudioType));
		} else if (key == u"maw_glass"_q
			|| key == u"md3"_q
			|| key == u"maw_base_md3"_q
			|| key == u"maw_accent_color"_q) {
			update();
		}
	}, lifetime());

	_impl->syncFromPlayer(Media::Player::instance()->getState(kAudioType));
}

Widget::~Widget() = default;

bool Widget::isActive() const {
	return GlobalState().active;
}

void Widget::updateAnchor(const QRect &sectionRect, int topBarBottomY) {
	_impl->anchorArea = sectionRect;
	_impl->anchorTopY = topBarBottomY;
	_impl->updateGeometryNow();
}

rpl::producer<> Widget::layoutChanged() const {
	return _impl->layoutChanges.events();
}

void Widget::openExpandedPlayer() {
	auto &st = GlobalState();
	if (!st.active) {
		return;
	}
	st.setWallpaperEnabled(!st.wallpaperEnabled);
	_impl->syncFrameTimer();
	update();
}

void Widget::closeExpandedPlayer() {
	GlobalState().setWallpaperEnabled(false);
	update();
}

void Widget::paintEvent(QPaintEvent *e) {
	const auto &st = GlobalState();
	const auto appear = Clamp01(
		_impl->appearAnim.value(st.active ? 1. : 0.));
	if (appear <= 0.001) {
		return;
	}

	QPainter p(this);
	auto hq = PainterHighQualityEnabler(p);
	p.setOpacity(appear);

	const auto r = QRectF(rect());
	const auto dark = Window::Theme::IsNightMode();
	const auto isMd3e = Maw::Glass::Md3ExpressiveMode();
	const auto isGlass = Maw::Glass::Enabled();
	const auto isBaseMd3 = Maw::Glass::BaseMd3Mode();

	const auto wpAlpha = st.wallpaperAlpha();
	const auto wpInk = (!st.ambientBackdrop.isNull()
		? (st.backdropIsLight ? QColor(18, 18, 22) : QColor(255, 255, 255))
		: (dark ? QColor(255, 255, 255) : QColor(18, 18, 22)));
	const auto fgPrimary = Blend(st::windowFg->c, wpInk, wpAlpha);
	const auto fgSecondary = Blend(
		st::windowSubTextFg->c,
		WithAlpha(wpInk, 165),
		wpAlpha);
	const auto accent = isMd3e
		? style::CurrentMd3Palette(dark).primary
		: ((isGlass || isBaseMd3)
			? Maw::Glass::AccentColor()
			: st::windowActiveTextFg->c);

	// 1. Mini rounded album cover (or SVG music note)
	const auto iconSz = S(22);
	const auto iconRect = QRectF(
		r.left() + S(6),
		r.center().y() - iconSz * 0.5,
		iconSz,
		iconSz);
	DrawRoundedCover(
		p,
		iconRect,
		S(6),
		st.cover,
		WithAlpha(fgPrimary, dark ? 26 : 18),
		WithAlpha(fgPrimary, 210));

	// 2. Non-truncated scrolling karaoke text (soft edge fade instead of "...")
	const auto eqCenterX = r.right() - S(12);
	const auto textLeft = iconRect.right() + S(8);
	const auto textW = std::max(20., eqCenterX - S(12) - textLeft);
	const auto textRect = QRectF(textLeft, r.top(), textW, r.height());

	const auto dpr = devicePixelRatioF();
	const auto layerW = std::max(1, int(std::ceil(textW * dpr)));
	const auto layerH = std::max(1, int(std::ceil(r.height() * dpr)));
	QPixmap textLayer(layerW, layerH);
	textLayer.setDevicePixelRatio(dpr);
	textLayer.fill(Qt::transparent);

	bool needsEdgeFade = false;
	{
		QPainter tp(&textLayer);
		tp.setRenderHint(QPainter::Antialiasing, true);
		tp.setRenderHint(QPainter::TextAntialiasing, true);

		const auto localBox = QRectF(0., 0., textW, r.height());
		const auto fm = QFontMetricsF(_impl->compactFont);

		const auto drawScrollingLine = [&](
				const QString &txt,
				float64 prog,
				float64 yOff,
				float64 op,
				bool karaoke) {
			if (txt.isEmpty() || op <= 0.01) {
				return;
			}
			tp.save();
			tp.setOpacity(op);
			const auto fullW = fm.horizontalAdvance(txt);
			qreal scrollX = 0.;
			if (fullW > textW - S(2)) {
				needsEdgeFade = true;
				const auto overflow = fullW - (textW - S(6));
				if (karaoke) {
					const auto follow = Clamp01((prog - 0.12) / 0.76);
					const auto eased = follow * follow * (3. - 2. * follow);
					scrollX = -overflow * eased;
				} else {
					// Gentle continuous ping-pong scroll for long track titles
					const auto cycle = 0.5 - 0.5 * std::cos(st.phaseSec * 0.55);
					scrollX = -overflow * cycle;
				}
			}
			const auto drawR = QRectF(
				scrollX,
				yOff,
				std::max(textW, fullW + S(8)),
				r.height());
			if (karaoke) {
				DrawKaraokeText(
					tp,
					drawR,
					txt,
					_impl->compactFont,
					prog,
					fgPrimary,
					WithAlpha(fgSecondary, 165),
					Qt::AlignLeft | Qt::AlignVCenter);
			} else {
				tp.setFont(_impl->compactFont);
				tp.setPen(fgPrimary);
				tp.drawText(drawR, Qt::AlignLeft | Qt::AlignVCenter, txt);
			}
			tp.restore();
		};

		if (_impl->hasSyncedLyrics() && !_impl->currLineText.isEmpty()) {
			const auto cross = Clamp01(_impl->lineCrossfadeAnim.value(1.));
			if (cross < 0.99 && !_impl->prevLineText.isEmpty()) {
				drawScrollingLine(_impl->prevLineText, 1., -S(7) * cross, 1. - cross, true);
			}
			drawScrollingLine(
				_impl->currLineText,
				_impl->smoothProg,
				S(7) * (1. - cross),
				cross,
				true);
		} else if (_impl->hasSyncedLyrics() && st.isInstrumentalNow()) {
			DrawPulsingDots(
				tp,
				QPointF(S(18), localBox.center().y()),
				S(2.4),
				S(8),
				st.phaseSec,
				WithAlpha(fgPrimary, 200));
		} else {
			drawScrollingLine(st.title, 1., 0., 1., false);
		}

		if (needsEdgeFade && textW > S(24)) {
			tp.setCompositionMode(QPainter::CompositionMode_DestinationIn);
			QLinearGradient mask(0., 0., textW, 0.);
			const auto fadeFrac = std::min(0.10, S(12) / textW);
			mask.setColorAt(0., QColor(0, 0, 0, 0));
			mask.setColorAt(fadeFrac, QColor(0, 0, 0, 255));
			mask.setColorAt(1. - fadeFrac, QColor(0, 0, 0, 255));
			mask.setColorAt(1., QColor(0, 0, 0, 0));
			tp.fillRect(localBox, mask);
		}
	}
	p.drawPixmap(textRect.topLeft(), textLayer);

	// 3. Mini equalizer (accented when Lyrics Wallpaper mode is active)
	DrawMiniEqualizer(
		p,
		QPointF(eqCenterX, r.center().y()),
		S(11),
		st.phaseSec,
		st.playing,
		st.wallpaperEnabled ? accent : WithAlpha(fgPrimary, 190));
}

void Widget::mousePressEvent(QMouseEvent *e) {
	if (e->button() == Qt::RightButton) {
		_impl->showContextMenu(e->globalPosition().toPoint());
		e->accept();
		return;
	}
	if (e->button() == Qt::LeftButton) {
		openExpandedPlayer();
		e->accept();
	}
}

void Widget::mouseMoveEvent(QMouseEvent *e) {
	Ui::RpWidget::mouseMoveEvent(e);
}

void Widget::mouseReleaseEvent(QMouseEvent *e) {
	Ui::RpWidget::mouseReleaseEvent(e);
}

void Widget::leaveEventHook(QEvent *e) {
	Ui::RpWidget::leaveEventHook(e);
}

void Widget::contextMenuEvent(QContextMenuEvent *e) {
	_impl->showContextMenu(e->globalPos());
}

} // namespace Maw::MusicIsland
