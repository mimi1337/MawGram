#include "extera/maw_ghost.h"

#include "api/api_common.h"
#include "apiwrap.h"
#include "base/call_delayed.h"
#include "base/unixtime.h"
#include "core/application.h"
#include "core/core_settings.h"
#include "data/data_channel.h"
#include "data/data_forum_topic.h"
#include "data/data_histories.h"
#include "data/data_peer.h"
#include "data/data_replies_list.h"
#include "data/data_saved_sublist.h"
#include "data/data_session.h"
#include "data/data_story.h"
#include "data/data_user.h"
#include "extera/extera_config.h"
#include "history/history.h"
#include "history/history_item.h"
#include "lang/lang_keys.h"
#include "main/main_session.h"
#include "ui/layers/generic_box.h"
#include "ui/widgets/checkbox.h"
#include "ui/widgets/labels.h"
#include "window/window_controller.h"
#include "window/window_session_controller.h"
#include "styles/style_layers.h"

namespace Maw::Ghost {
namespace {

constexpr auto kReadAfterSendingDelay = crl::time(500);

// The server sends messages scheduled for less than ten seconds at once.
constexpr auto kScheduleDelay = TimeId(12);
constexpr auto kScheduleDelayWithProxy = TimeId(15);
constexpr auto kSentLateLimit = TimeId(60);

[[nodiscard]] QString ExceptionsKey() {
	return u"ghost_exceptions"_q;
}

[[nodiscard]] QStringList Exceptions() {
	return Extera::String(ExceptionsKey()).split(',', Qt::SkipEmptyParts);
}

void SendRead(not_null<History*> history, MsgId tillId) {
	if (!IsServerMsgId(tillId)) {
		return;
	}
	const auto session = &history->session();
	const auto peer = history->peer;
	history->owner().histories().sendRequest(
		history,
		Data::Histories::RequestType::ReadInbox,
		[=](Fn<void()> finish) {
			if (const auto channel = peer->asChannel()) {
				return session->api().request(MTPchannels_ReadHistory(
					channel->inputChannel(),
					MTP_int(tillId)
				)).done(finish).fail(finish).send();
			}
			return session->api().request(MTPmessages_ReadHistory(
				peer->input(),
				MTP_int(tillId)
			)).done([=](const MTPmessages_AffectedMessages &result) {
				session->api().applyAffectedMessages(peer, result);
				finish();
			}).fail(finish).send();
		});
}

void SendReadTopic(
		not_null<History*> history,
		MsgId rootId,
		MsgId tillId) {
	if (IsServerMsgId(tillId)) {
		history->session().api().request(MTPmessages_ReadDiscussion(
			history->peer->input(),
			MTP_int(rootId),
			MTP_int(tillId)
		)).send();
	}
}

void SendReadSublist(
		not_null<Data::SavedSublist*> sublist,
		MsgId tillId) {
	const auto parent = sublist->parentChat();
	if (parent && IsServerMsgId(tillId)) {
		parent->session().api().request(MTPmessages_ReadSavedHistory(
			parent->input(),
			sublist->sublistPeer()->input(),
			MTP_int(tillId)
		)).send();
	}
}

struct SessionState {
	// Chats that wait for a delayed receipt, so that a burst of sent
	// messages is followed by one request for each chat.
	base::flat_set<FullMsgId> waiting;

	// When the last message delayed by the ghost mode is sent.
	base::flat_map<PeerId, TimeId> scheduled;
};

[[nodiscard]] SessionState &StateFor(not_null<Main::Session*> session) {
	static auto map = base::flat_map<
		not_null<Main::Session*>,
		std::unique_ptr<SessionState>>();
	auto i = map.find(session);
	if (i == end(map)) {
		i = map.emplace(session, std::make_unique<SessionState>()).first;
		session->lifetime().add([=] {
			map.remove(session);
		});
	}
	return *i->second;
}

// Messages scheduled by the user are sent when nobody reads the chat.
[[nodiscard]] bool ScheduledByUser(not_null<HistoryItem*> item) {
	if (!item->isFromScheduled()) {
		return false;
	}
	const auto history = item->history();
	const auto &scheduled = StateFor(&history->session()).scheduled;
	const auto i = scheduled.find(history->peer->id);
	return (i == end(scheduled))
		|| (item->date() > i->second + kSentLateLimit);
}

[[nodiscard]] TimeId ScheduleTime() {
	return base::unixtime::now()
		+ (Core::App().settings().proxy().isEnabled()
			? kScheduleDelayWithProxy
			: kScheduleDelay);
}

void ExceptionsBox(
		not_null<Ui::GenericBox*> box,
		not_null<Main::Session*> session) {
	box->setTitle(tr::lng_maw_ghost_exceptions());
	auto checks = std::vector<std::pair<QString, not_null<Ui::Checkbox*>>>();
	for (const auto &id : Exceptions()) {
		const auto peer = session->data().peerLoaded(
			PeerId(id.toULongLong()));
		checks.emplace_back(id, box->addRow(object_ptr<Ui::Checkbox>(
			box,
			peer ? peer->name() : id,
			true,
			st::defaultBoxCheckbox)));
	}
	box->addRow(object_ptr<Ui::FlatLabel>(
		box,
		(checks.empty()
			? tr::lng_maw_ghost_exceptions_empty()
			: tr::lng_maw_ghost_exceptions_about()),
		st::boxDividerLabel));
	if (checks.empty()) {
		box->addButton(tr::lng_close(), [=] { box->closeBox(); });
		return;
	}
	box->addButton(tr::lng_settings_save(), [=] {
		auto left = QStringList();
		for (const auto &[id, checkbox] : checks) {
			if (checkbox->checked()) {
				left.push_back(id);
			}
		}
		Extera::Config::Instance().setString(ExceptionsKey(), left.join(','));
		box->closeBox();
	});
	box->addButton(tr::lng_cancel(), [=] { box->closeBox(); });
}

} // namespace

bool IsException(not_null<const PeerData*> peer) {
	const auto value = Extera::String(ExceptionsKey());
	if (value.isEmpty()) {
		return false;
	}
	const auto id = QString::number(peer->id.value);
	for (const auto part : QStringView(value).split(',')) {
		if (part == id) {
			return true;
		}
	}
	return false;
}

void SetException(not_null<const PeerData*> peer, bool exception) {
	auto list = Exceptions();
	list.removeAll(QString::number(peer->id.value));
	if (exception) {
		list.push_back(QString::number(peer->id.value));
	}
	Extera::Config::Instance().setString(ExceptionsKey(), list.join(','));
}

rpl::producer<int> ExceptionsCountValue() {
	return Extera::Config::Instance().stringChanges(
		ExceptionsKey()
	) | rpl::map([](const QString &value) {
		return int(value.split(',', Qt::SkipEmptyParts).size());
	});
}

void ShowExceptionsBox(not_null<Window::SessionController*> controller) {
	controller->show(Box(ExceptionsBox, &controller->session()));
}

bool HidesRead(not_null<const PeerData*> peer) {
	return Extera::GhostRead() && !IsException(peer);
}

bool HidesTyping(not_null<const PeerData*> peer) {
	return Extera::GhostTyping() && !IsException(peer);
}

bool HidesStories(not_null<const PeerData*> peer) {
	return Extera::GhostStories() && !IsException(peer);
}

void ReadOnServer(not_null<History*> history) {
	auto &histories = history->owner().histories();
	histories.readInbox(history);
	if (!HidesRead(history->peer)) {
		return;
	} else if (history->lastServerMessageKnown()) {
		if (const auto last = history->lastServerMessage()) {
			SendRead(history, last->id);
		}
		return;
	}
	histories.requestDialogEntry(history, [=] {
		if (const auto last = history->lastServerMessage()) {
			SendRead(history, last->id);
		}
	});
}

void ReadOnServer(not_null<HistoryItem*> item) {
	if (!item->isRegular()) {
		return;
	}
	const auto history = item->history();
	const auto topic = item->topic();
	const auto sublist = item->savedSublist();
	const auto inParentChat = sublist && sublist->parentChat();
	if (topic) {
		topic->replies()->readTill(item);
	} else if (inParentChat) {
		sublist->readTill(item);
	} else {
		history->owner().histories().readInboxTill(item);
	}
	if (!HidesRead(history->peer)) {
		return;
	} else if (topic) {
		SendReadTopic(history, topic->rootId(), item->id);
	} else if (inParentChat) {
		SendReadSublist(sublist, item->id);
	} else {
		SendRead(history, item->id);
	}
}

void ReadAfterSending(not_null<HistoryItem*> sent) {
	const auto history = sent->history();
	if (!Extera::Bool(u"ayu_ghost_read_after"_q)
		|| !HidesRead(history->peer)
		|| ScheduledByUser(sent)) {
		return;
	}
	const auto session = &history->session();
	const auto topic = sent->topic();
	const auto sublist = sent->savedSublist();
	const auto key = topic
		? FullMsgId(history->peer->id, topic->rootId())
		: (sublist && sublist->parentChat())
		? FullMsgId(sublist->sublistPeer()->id, MsgId())
		: FullMsgId(history->peer->id, MsgId());
	if (!StateFor(session).waiting.emplace(key).second) {
		return;
	}
	const auto itemId = sent->fullId();
	base::call_delayed(kReadAfterSendingDelay, session, [=] {
		StateFor(session).waiting.remove(key);
		if (const auto item = session->data().message(itemId)) {
			ReadOnServer(item);
		}
	});
}

bool SendSilently(not_null<const PeerData*> peer) {
	return Extera::Bool(u"ghost_silent"_q)
		&& Extera::GhostActive()
		&& !IsException(peer);
}

void ApplyScheduling(
		not_null<History*> history,
		Api::SendOptions &options) {
	const auto peer = history->peer;
	const auto user = peer->asUser();
	if (!Extera::Bool(u"ghost_schedule"_q)
		|| !Extera::GhostOnline()
		|| IsException(peer)
		|| options.scheduled
		|| options.shortcutId
		|| options.welcomeTemplate
		|| options.starsApproved
		|| options.price
		|| options.stakeNanoTon
		|| options.ttlSeconds
		|| options.suggest
		|| peer->isSelf()
		|| peer->isBroadcast()
		|| peer->isMonoforum()
		|| (user && user->isBot())) {
		return;
	}
	options.mawGhostScheduled = true;
	RefreshScheduling(history, options);
	if (const auto window = Core::App().activeWindow()) {
		window->showToast(tr::lng_maw_ghost_scheduled(tr::now));
	}
}

void RefreshScheduling(
		not_null<History*> history,
		Api::SendOptions &options) {
	if (!options.mawGhostScheduled) {
		return;
	}
	options.scheduled = std::max(options.scheduled, ScheduleTime());
	StateFor(&history->session()).scheduled[history->peer->id]
		= options.scheduled;
}

bool PromptBeforeStory(not_null<Data::Story*> story) {
	return Extera::Bool(u"ghost_story_prompt"_q)
		&& !Extera::GhostStories()
		&& !story->out()
		&& !story->peer()->isSelf()
		&& !IsException(story->peer());
}

} // namespace Maw::Ghost
