#include "extera/extera_supporter_gifts.h"

#include "crl/crl_time.h"
#include "core/application.h"
#include "extera/maw_optimization.h"

#if __has_include("extera/mawgift_local_secret.h")
#include "extera/mawgift_local_secret.h"
#endif

#ifndef MAWGIFT_CLIENT_TOKEN
#define MAWGIFT_CLIENT_TOKEN ""
#endif
#include "main/main_account.h"
#include "main/main_domain.h"
#include "main/main_session.h"
#include "styles/style_boxes.h"
#include "styles/style_layers.h"
#include "ui/layers/generic_box.h"
#include "ui/widgets/labels.h"
#include "window/window_controller.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QJsonParseError>
#include <QtCore/QObject>
#include <QtCore/QTimer>
#include <QtCore/QUrl>
#include <QtCore/QUuid>
#include <QtGui/QGuiApplication>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkReply>
#include <QtNetwork/QNetworkRequest>

#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <set>

namespace Extera::SupporterGifts {
namespace {

const auto kApiBase = u"https://79-174-81-218.sslip.io/mawgift/api/v1/gifts/"_q;
const auto kIssueUrl = u"https://79-174-81-218.sslip.io/mawgift/api/v1/gifts/issue"_q;
const auto kAssetBase = u"https://79-174-81-218.sslip.io/mawgift/assets/komaru_"_q;
const auto kModerationBase = u"https://79-174-81-218.sslip.io/mawgift/api/v1/moderation/"_q;
constexpr auto kRefreshEvery = crl::time(30000);
constexpr auto kRetryAfterError = crl::time(10000);
constexpr auto kIssuers = std::array<uint64, 3>{
	5026834657ULL,
	5592511182ULL,
	1312687739ULL,
};

struct State {
	std::map<uint64, Gift> gifts;
	std::set<uint64> loading;
	std::map<uint64, crl::time> watched;
	std::map<uint64, crl::time> lastAttempt;
	std::map<QString, QImage> artwork;
	std::set<QString> artworkLoading;
	std::map<uint64, Moderation> moderation;
	std::set<uint64> moderationLoading;
	std::set<uint64> moderationWatched;
	std::map<uint64, crl::time> moderationLastAttempt;
	std::map<uint64, int> notifiedModeration;
	QTimer *timer = nullptr;
};

State &GetState() {
	static auto result = State();
	return result;
}

rpl::event_stream<> &ChangesStream() {
	static auto result = rpl::event_stream<>();
	return result;
}

[[nodiscard]] Gift ParseGift(const QJsonObject &object) {
	auto result = Gift();
	result.number = object.value(u"number"_q).toInt();
	result.recipientId = uint64(object.value(u"recipient_id"_q).toDouble());
	result.issuerId = uint64(object.value(u"issuer_id"_q).toDouble());
	result.artKey = object.value(u"art_key"_q).toString();
	result.message = object.value(u"message"_q).toString();
	result.issuedAt = object.value(u"issued_at"_q).toInt();
	return result;
}

[[nodiscard]] Moderation ParseModeration(const QJsonObject &object) {
	auto result = Moderation();
	result.banned = object.value(u"banned"_q).toBool();
	result.revision = object.value(u"revision"_q).toInt();
	result.updatedAt = int(object.value(u"updated_at"_q).toDouble());
	result.reason = object.value(u"reason"_q).toString();
	result.notice = object.value(u"notice"_q).toString();
	return result;
}

void EnsureTimer();

bool NotifyBanned(uint64 userId, const QString &notice) {
	auto shown = false;
	Core::App().enumerateWindows([&](not_null<Window::Controller*> window) {
		if (shown) {
			return;
		}
		const auto session = window->maybeSession();
		if (!session || session->userId().bare != userId) {
			return;
		}
		shown = true;
		const auto text = notice.isEmpty()
			? u"вы были забанены в нашем клиенте"_q
			: notice;
		window->show(Box([=](not_null<Ui::GenericBox*> box) {
			box->setTitle(rpl::single(u"MawGram"_q));
			box->addRow(object_ptr<Ui::FlatLabel>(
				box,
				rpl::single(text),
				st::boxLabel));
			box->addButton(rpl::single(u"OK"_q), [=] {
				box->closeBox();
			});
		}));
	});
	return shown;
}

void RefreshModeration(uint64 userId, bool force = false) {
	if (!userId) {
		return;
	}
	auto &state = GetState();
	state.moderationWatched.insert(userId);
	EnsureTimer();
	const auto now = crl::now();
	if (state.moderationLoading.contains(userId)) {
		return;
	}
	if (!force) {
		const auto i = state.moderationLastAttempt.find(userId);
		if (i != end(state.moderationLastAttempt) && now - i->second < kRefreshEvery) {
			return;
		}
	}
	state.moderationLoading.insert(userId);
	state.moderationLastAttempt[userId] = now;
	auto request = QNetworkRequest(QUrl(kModerationBase + QString::number(userId)));
	request.setRawHeader("User-Agent", "MawGram");
	request.setAttribute(
		QNetworkRequest::CacheLoadControlAttribute,
		QNetworkRequest::AlwaysNetwork);
	const auto reply = SharedNetworkManager()->get(request);
	QObject::connect(reply, &QNetworkReply::finished, reply, [reply, userId] {
		reply->deleteLater();
		auto &state = GetState();
		state.moderationLoading.erase(userId);
		if (reply->error() != QNetworkReply::NoError) {
			state.moderationLastAttempt[userId] = crl::now() - kRefreshEvery + kRetryAfterError;
			return;
		}
		auto error = QJsonParseError();
		const auto document = QJsonDocument::fromJson(reply->readAll(), &error);
		if (error.error != QJsonParseError::NoError
			|| !document.isObject()
			|| !document.object().value(u"ok"_q).toBool()) {
			return;
		}
		const auto moderation = ParseModeration(document.object());
		state.moderation[userId] = moderation;
		if (moderation.banned) {
			auto &notified = state.notifiedModeration[userId];
			if (notified != moderation.revision
				&& NotifyBanned(userId, moderation.notice)) {
				notified = moderation.revision;
			}
		} else {
			state.notifiedModeration[userId] = moderation.revision;
		}
	});
}

void EnsureTimer() {
	auto &state = GetState();
	if (state.timer) {
		return;
	}
	state.timer = new QTimer(QCoreApplication::instance());
	state.timer->setInterval(int(kRefreshEvery));
	QObject::connect(state.timer, &QTimer::timeout, [] {
		if (QGuiApplication::applicationState() == Qt::ApplicationActive) {
			const auto watched = GetState().watched;
			for (const auto &entry : watched) {
				Refresh(entry.first, true);
			}
		}
		const auto moderationWatched = GetState().moderationWatched;
		for (const auto userId : moderationWatched) {
			RefreshModeration(userId, true);
		}
	});
	state.timer->start();
}

} // namespace

rpl::producer<> Changes() {
	return ChangesStream().events();
}

void Start() {
	static auto started = false;
	if (started) {
		return;
	}
	started = true;
	EnsureTimer();
	static auto lifetime = rpl::lifetime();
	const auto watchAccounts = [] {
		for (const auto account : Core::App().domain().orderedAccounts()) {
			if (const auto session = account->maybeSession()) {
				WatchModeration(session->userId().bare);
			}
		}
	};
	watchAccounts();
	Core::App().domain().accountsChanges(
	) | rpl::on_next([=] {
		watchAccounts();
	}, lifetime);
}

void WatchModeration(uint64 userId) {
	RefreshModeration(userId, false);
}

Moderation ModerationFor(uint64 userId) {
	const auto i = GetState().moderation.find(userId);
	return (i != end(GetState().moderation)) ? i->second : Moderation();
}

void SetBanned(
		uint64 issuerId,
		uint64 userId,
		bool banned,
		const QString &reason,
		std::function<void(bool, const QString &)> done) {
	auto request = QNetworkRequest(QUrl(
		kModerationBase + QString::number(userId)
		+ (banned ? u"/ban"_q : u"/unban"_q)));
	request.setHeader(QNetworkRequest::ContentTypeHeader, u"application/json"_q);
	request.setRawHeader("User-Agent", "MawGram");
	request.setRawHeader("X-MawGift-Token", QByteArray(MAWGIFT_CLIENT_TOKEN));
	request.setRawHeader("X-MawGram-Client", "desktop");
	auto body = QJsonObject();
	body.insert(u"issuer_id"_q, double(issuerId));
	if (banned) {
		body.insert(u"reason"_q, reason.left(200));
	}
	const auto reply = SharedNetworkManager()->post(
		request,
		QJsonDocument(body).toJson(QJsonDocument::Compact));
	QObject::connect(reply, &QNetworkReply::finished, reply, [reply, userId, banned, done = std::move(done)] {
		reply->deleteLater();
		auto error = QJsonParseError();
		const auto document = QJsonDocument::fromJson(reply->readAll(), &error);
		if (error.error != QJsonParseError::NoError || !document.isObject()) {
			done(false, u"Сервер вернул неожиданный ответ."_q);
			return;
		}
		const auto root = document.object();
		if (!root.value(u"ok"_q).toBool()) {
			const auto errorValue = root.value(u"error"_q);
			const auto reason = errorValue.isObject()
				? errorValue.toObject().value(u"message"_q).toString()
				: root.value(u"message"_q).toString();
			done(false, reason.isEmpty() ? reply->errorString() : reason);
			return;
		}
		const auto moderation = ParseModeration(root.value(u"moderation"_q).toObject());
		auto &state = GetState();
		state.moderation[userId] = moderation;
		if (moderation.banned) {
			auto &notified = state.notifiedModeration[userId];
			if (notified != moderation.revision
				&& NotifyBanned(userId, moderation.notice)) {
				notified = moderation.revision;
			}
		} else {
			state.notifiedModeration[userId] = moderation.revision;
		}
		const auto changed = root.value(u"changed"_q).toBool();
		done(true, changed
			? (banned ? u"Пользователь забанен."_q : u"Бан снят."_q)
			: (banned ? u"Пользователь уже забанен."_q : u"Пользователь не забанен."_q));
	});
}

void EnsureArtwork(const QString &tier) {
	if (tier != u"silver"_q && tier != u"gold"_q && tier != u"diamond"_q) {
		return;
	}
	auto &state = GetState();
	if (state.artwork.contains(tier) || state.artworkLoading.contains(tier)) {
		return;
	}
	state.artworkLoading.insert(tier);
	auto request = QNetworkRequest(QUrl(kAssetBase + tier + u".png"_q));
	request.setRawHeader("User-Agent", "MawGram");
	request.setAttribute(
		QNetworkRequest::CacheLoadControlAttribute,
		QNetworkRequest::AlwaysNetwork);
	const auto reply = SharedNetworkManager()->get(request);
	QObject::connect(reply, &QNetworkReply::finished, reply, [reply, tier] {
		reply->deleteLater();
		auto &state = GetState();
		state.artworkLoading.erase(tier);
		if (reply->error() != QNetworkReply::NoError) {
			return;
		}
		auto image = QImage::fromData(reply->readAll(), "PNG");
		if (image.isNull()) {
			return;
		}
		state.artwork[tier] = std::move(image);
		ChangesStream().fire({});
	});
}

QImage Artwork(const QString &tier) {
	auto &state = GetState();
	const auto i = state.artwork.find(tier);
	return (i != end(state.artwork)) ? i->second : QImage();
}

bool CanIssue(uint64 userId) {
	return std::find(begin(kIssuers), end(kIssuers), userId) != end(kIssuers);
}

Gift ForUser(uint64 userId) {
	const auto i = GetState().gifts.find(userId);
	return (i != end(GetState().gifts)) ? i->second : Gift();
}

void Issue(
		uint64 issuerId,
		uint64 recipientId,
		const QString &artKey,
		const QString &message,
		std::function<void(bool, const QString &)> done) {
	auto request = QNetworkRequest(QUrl(kIssueUrl));
	request.setHeader(QNetworkRequest::ContentTypeHeader, u"application/json"_q);
	request.setRawHeader("User-Agent", "MawGram");
	request.setRawHeader("X-MawGift-Token", QByteArray(MAWGIFT_CLIENT_TOKEN));
	request.setRawHeader("X-MawGram-Client", "desktop");
	request.setRawHeader(
		"Idempotency-Key",
		QUuid::createUuid().toString(QUuid::WithoutBraces).toUtf8());
	auto body = QJsonObject();
	body.insert(u"issuer_id"_q, double(issuerId));
	body.insert(u"recipient_id"_q, double(recipientId));
	body.insert(u"tier"_q, artKey);
	body.insert(u"art_key"_q, artKey);
	body.insert(u"message"_q, message.left(200));
	const auto reply = SharedNetworkManager()->post(
		request,
		QJsonDocument(body).toJson(QJsonDocument::Compact));
	QObject::connect(reply, &QNetworkReply::finished, reply, [reply, recipientId, done = std::move(done)] {
		reply->deleteLater();
		const auto bytes = reply->readAll();
		auto error = QJsonParseError();
		const auto document = QJsonDocument::fromJson(bytes, &error);
		if (error.error != QJsonParseError::NoError || !document.isObject()) {
			done(false, u"Сервер вернул неожиданный ответ."_q);
			return;
		}
		const auto root = document.object();
		if (!root.value(u"ok"_q).toBool()) {
			const auto errorValue = root.value(u"error"_q);
			const auto reason = errorValue.isObject()
				? errorValue.toObject().value(u"message"_q).toString()
				: (errorValue.isString()
					? errorValue.toString()
					: root.value(u"message"_q).toString());
			done(false, reason.isEmpty() ? reply->errorString() : reason);
			return;
		}
		const auto object = root.value(u"gift"_q).toObject();
		const auto gift = ParseGift(object);
		if (!gift) {
			done(false, u"Сервер не вернул данные подарка."_q);
			return;
		}
		auto &state = GetState();
		state.gifts[recipientId] = gift;
		ChangesStream().fire({});
		done(true, root.value(u"created"_q).toBool()
			? u"Подарок #"_q + QString::number(gift.number).rightJustified(4, u'0') + u" выдан."_q
			: u"У получателя уже есть подарок #"_q + QString::number(gift.number).rightJustified(4, u'0') + u"."_q);
	});
}

void Refresh(uint64 userId, bool force) {
	if (!userId) {
		return;
	}
	auto &state = GetState();
	EnsureTimer();
	const auto now = crl::now();
	if (!force) {
		auto &watched = state.watched;
		watched[userId] = now;
		constexpr auto kMaxWatchedProfiles = 32;
		while (watched.size() > kMaxWatchedProfiles) {
			auto oldest = begin(watched);
			for (auto i = begin(watched); i != end(watched); ++i) {
				if (i->second < oldest->second) {
					oldest = i;
				}
			}
			watched.erase(oldest);
		}
	}
	if (state.loading.contains(userId)) {
		return;
	}
	if (!force) {
		const auto i = state.lastAttempt.find(userId);
		if (i != end(state.lastAttempt) && now - i->second < kRefreshEvery) {
			return;
		}
	}
	state.loading.insert(userId);
	state.lastAttempt[userId] = now;

	auto request = QNetworkRequest(QUrl(kApiBase + QString::number(userId)));
	request.setRawHeader("User-Agent", "MawGram");
	request.setAttribute(
		QNetworkRequest::CacheLoadControlAttribute,
		QNetworkRequest::AlwaysNetwork);
	const auto reply = SharedNetworkManager()->get(request);
	QObject::connect(reply, &QNetworkReply::finished, reply, [reply, userId] {
		reply->deleteLater();
		auto &state = GetState();
		state.loading.erase(userId);
		if (reply->error() != QNetworkReply::NoError) {
			state.lastAttempt[userId] = crl::now() - kRefreshEvery + kRetryAfterError;
			return;
		}
		const auto bytes = reply->readAll();
		auto error = QJsonParseError();
		const auto document = QJsonDocument::fromJson(bytes, &error);
		if (error.error != QJsonParseError::NoError || !document.isObject()) {
			return;
		}
		const auto array = document.object().value(u"gifts"_q).toArray();
		auto parsed = Gift();
		for (const auto &value : array) {
			const auto candidate = ParseGift(value.toObject());
			if (candidate.number > 0
				&& candidate.recipientId == userId
				&& (!parsed || candidate.number < parsed.number)) {
				parsed = candidate;
			}
		}
		auto changed = false;
		if (parsed) {
			const auto i = state.gifts.find(userId);
			if (i == end(state.gifts)
				|| i->second.number != parsed.number
				|| i->second.message != parsed.message
				|| i->second.artKey != parsed.artKey) {
				state.gifts[userId] = parsed;
				changed = true;
			}
		} else {
			changed = state.gifts.erase(userId) > 0;
		}
		if (changed) {
			ChangesStream().fire({});
		}
	});
}

} // namespace Extera::SupporterGifts
