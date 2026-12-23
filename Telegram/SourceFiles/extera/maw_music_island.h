#pragma once

#include "ui/rp_widget.h"

#include <QtCore/QRect>
#include <rpl/producer.h>

namespace Window {
class SessionController;
} // namespace Window

namespace Maw::MusicIsland {

[[nodiscard]] bool Enabled();

class Widget final : public Ui::RpWidget {
public:
	Widget(
		QWidget *parent,
		not_null<Window::SessionController*> controller);
	~Widget() override;

	void updateAnchor(const QRect &sectionRect, int topBarBottomY);
	[[nodiscard]] bool isActive() const;
	[[nodiscard]] rpl::producer<> layoutChanged() const;

	void openExpandedPlayer();
	void closeExpandedPlayer();

protected:
	void paintEvent(QPaintEvent *e) override;
	void mouseMoveEvent(QMouseEvent *e) override;
	void mousePressEvent(QMouseEvent *e) override;
	void mouseReleaseEvent(QMouseEvent *e) override;
	void leaveEventHook(QEvent *e) override;
	void contextMenuEvent(QContextMenuEvent *e) override;

private:
	struct Impl;
	std::unique_ptr<Impl> _impl;

};

void ShowOverlay(not_null<Window::SessionController*> controller);
void PaintAmbientBackdropSlice(
	QPainter &p,
	const QWidget *widget,
	const QRect &rect,
	bool blurred);
void PaintLyricsWallpaper(QPainter &p, QWidget *widget, const QRect &clip);
[[nodiscard]] bool IsLyricsWallpaperActive();

} // namespace Maw::MusicIsland
