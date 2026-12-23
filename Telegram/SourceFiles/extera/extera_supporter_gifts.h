#pragma once

#include <QtGui/QImage>

#include <functional>

namespace Extera::SupporterGifts {

struct Gift {
	int number = 0;
	uint64 recipientId = 0;
	uint64 issuerId = 0;
	QString artKey;
	QString message;
	int issuedAt = 0;

	[[nodiscard]] explicit operator bool() const {
		return number > 0;
	}
};

struct Moderation {
	bool banned = false;
	int revision = 0;
	int updatedAt = 0;
	QString reason;
	QString notice;
};

void Start();
void Refresh(uint64 userId, bool force = false);

[[nodiscard]] Gift ForUser(uint64 userId);
[[nodiscard]] rpl::producer<> Changes();
[[nodiscard]] bool CanIssue(uint64 userId);
void EnsureArtwork(const QString &tier);
[[nodiscard]] QImage Artwork(const QString &tier);
void WatchModeration(uint64 userId);
[[nodiscard]] Moderation ModerationFor(uint64 userId);
void SetBanned(
	uint64 issuerId,
	uint64 userId,
	bool banned,
	const QString &reason,
	std::function<void(bool, const QString &)> done);
void Issue(
	uint64 issuerId,
	uint64 recipientId,
	const QString &artKey,
	const QString &message,
	std::function<void(bool, const QString &)> done);

} // namespace Extera::SupporterGifts
