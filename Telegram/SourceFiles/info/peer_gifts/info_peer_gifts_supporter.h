#pragma once

#include "extera/extera_supporter_gifts.h"
#include "ui/abstract_button.h"
#include "ui/rp_widget.h"

namespace Info::PeerGifts {

class SupporterGiftCard final : public Ui::RpWidget {
public:
	explicit SupporterGiftCard(QWidget *parent);

	void setGift(const Extera::SupporterGifts::Gift &gift);

protected:
	void paintEvent(QPaintEvent *e) override;

private:
	Extera::SupporterGifts::Gift _gift;
};

} // namespace Info::PeerGifts

namespace Info::PeerGifts {

void ShowSupporterModerationDialog(
	QWidget *parent,
	uint64 issuerId,
	uint64 targetUserId);

} // namespace Info::PeerGifts
