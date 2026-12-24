#include "extera/maw_spy.h"

#include "api/api_text_entities.h"
#include "base/random.h"
#include "base/unixtime.h"
#include "base/weak_ptr.h"
#include "core/file_utilities.h"
#include "core/mime_type.h"
#include "data/data_document.h"
#include "data/data_document_media.h"
#include "data/data_file_origin.h"
#include "data/data_media_types.h"
#include "data/data_peer.h"
#include "data/data_photo.h"
#include "data/data_photo_media.h"
#include "data/data_session.h"
#include "extera/extera_config.h"
#include "history/history.h"
#include "history/history_item.h"
#include "lang/lang_keys.h"
#include "main/main_session.h"
#include "settings.h"
#include "ui/boxes/confirm_box.h"
#include "ui/image/image.h"
#include "ui/layers/generic_box.h"
#include "ui/painter.h"
#include "ui/text/format_values.h"
#include "ui/text/text_utilities.h"
#include "ui/vertical_list.h"
#include "ui/widgets/buttons.h"
#include "ui/widgets/labels.h"
#include "ui/widgets/popup_menu.h"
#include "ui/wrap/vertical_layout.h"
#include "window/window_session_controller.h"
#include "styles/style_boxes.h"
#include "styles/style_layers.h"
#include "styles/style_menu_icons.h"

#include <QtCore/QDataStream>
#include <QtCore/QDir>
#include <QtCore/QDirIterator>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QMimeDatabase>
#include <QtCore/QRegularExpression>
#include <QtGui/QImageReader>

namespace Maw::Spy {
namespace {

constexpr auto kPage = 50;
constexpr auto kThumbnailHeight = 240;
constexpr auto kGiveUpAfter = 10 * 60 * crl::time(1000);
constexpr auto kMaxPending = 500;
constexpr auto kMaxPendingSize = int64(1024 * 1024 * 1024);

struct Pending {
	FullMsgId id;
	QString target;
	std::shared_ptr<Data::PhotoMedia> photo;
	DocumentData *document = nullptr;
	std::shared_ptr<Data::DocumentMedia> documentMedia;
	crl::time since = 0;
};

struct Record {
	MsgId id = 0;
	PeerId from = 0;
	TimeId date = 0;
	TextWithEntities text;
	QString media;
};

[[nodiscard]] QString MediaFolder(
		not_null<Main::Session*> session,
		PeerId peerId) {
	return Folder(session) + u"media/"_q + QString::number(peerId.value) + '/';
}

[[nodiscard]] QString TimesPath(
		not_null<Main::Session*> session,
		PeerId peerId) {
	return Folder(session) + QString::number(peerId.value) + u".times"_q;
}

[[nodiscard]] int64 SizeLimit() {
	constexpr auto kMb = int64(1024 * 1024);
	switch (Extera::Int(u"maw_deleted_media_limit"_q)) {
	case 0: return 10 * kMb;
	case 1: return 50 * kMb;
	case 2: return 200 * kMb;
	case 3: return 1024 * kMb;
	}
	return std::numeric_limits<int64>::max();
}

[[nodiscard]] QString Extension(not_null<DocumentData*> document) {
	auto suffix = QFileInfo(document->filename()).suffix();
	static const auto kBad = QRegularExpression(u"[^A-Za-z0-9]"_q);
	suffix.remove(kBad);
	if (!suffix.isEmpty()) {
		return suffix.left(16);
	}
	const auto preferred = QMimeDatabase().mimeTypeForName(
		document->mimeString()).preferredSuffix();
	return !preferred.isEmpty()
		? preferred
		: document->isVoiceMessage()
		? u"ogg"_q
		: (document->isVideoFile() || document->isVideoMessage())
		? u"mp4"_q
		: u"bin"_q;
}

// All the files are named by the message id.
[[nodiscard]] base::flat_map<MsgId, QString> SavedFiles(
		not_null<Main::Session*> session,
		PeerId peerId) {
	auto result = base::flat_map<MsgId, QString>();
	const auto folder = MediaFolder(session, peerId);
	auto iterator = QDirIterator(folder, QDir::Files);
	while (iterator.hasNext()) {
		iterator.next();
		const auto info = iterator.fileInfo();
		if (const auto id = info.baseName().toLongLong()) {
			if (info.size() > 0) {
				result.emplace(MsgId(id), info.absoluteFilePath());
			}
		}
	}
	return result;
}

[[nodiscard]] QString SavedFile(FullMsgId id, not_null<Main::Session*> session) {
	const auto list = QDir(MediaFolder(session, id.peer)).entryInfoList(
		{ QString::number(id.msg.bare) + u".*"_q },
		QDir::Files);
	for (const auto &info : list) {
		if (info.size() > 0) {
			return info.absoluteFilePath();
		}
	}
	return QString();
}

class Saver final {
public:
	explicit Saver(not_null<Main::Session*> session) : _session(session) {
		_session->downloaderTaskFinished(
		) | rpl::on_next([=] {
			check();
		}, _lifetime);
	}

	void add(Pending pending) {
		if (ready(pending)) {
			return;
		}
		// A whole chat may be deleted at once, that is too much to load.
		auto size = pending.document ? pending.document->size : int64();
		for (const auto &one : _pending) {
			size += one.document ? one.document->size : int64();
		}
		if (int(_pending.size()) >= kMaxPending || size > kMaxPendingSize) {
			return;
		}
		start(pending);
		_pending.push_back(std::move(pending));
	}

	void clear(PeerId peerId = PeerId()) {
		_pending.erase(ranges::remove_if(_pending, [&](const Pending &one) {
			return !peerId || (one.id.peer == peerId);
		}), end(_pending));
	}

private:
	void start(const Pending &pending) {
		const auto origin = Data::FileOrigin(pending.id);
		if (pending.photo) {
			pending.photo->owner()->load(
				Data::PhotoSize::Large,
				origin,
				LoadFromCloudOrLocal,
				true);
		} else if (!pending.document->loading()) {
			pending.document->save(
				origin,
				pending.target,
				LoadFromCloudOrLocal,
				true);
		}
	}

	[[nodiscard]] static bool Write(
			const QString &path,
			const QByteArray &bytes) {
		auto file = QFile(path);
		if (bytes.isEmpty() || !file.open(QIODevice::WriteOnly)) {
			return false;
		} else if (file.write(bytes) == bytes.size()) {
			return true;
		}
		file.remove();
		return false;
	}

	[[nodiscard]] bool ready(const Pending &pending) {
		const auto document = pending.document;
		if (document && document->loading()) {
			return false;
		} else if (QFileInfo(pending.target).size() > 0) {
			return true;
		} else if (const auto &photo = pending.photo) {
			if (Write(
					pending.target,
					photo->imageBytes(Data::PhotoSize::Large))) {
				return true;
			}
			const auto image = photo->image(Data::PhotoSize::Large);
			return image
				&& image->original().save(pending.target, "JPG", 95);
		} else if (Write(pending.target, pending.documentMedia->bytes())) {
			return true;
		}
		const auto path = document->filepath(true);
		return !path.isEmpty()
			&& (path != pending.target)
			&& QFile::copy(path, pending.target);
	}

	void check() {
		const auto now = crl::now();
		for (auto i = begin(_pending); i != end(_pending);) {
			const auto document = i->document;
			const auto failed = !document
				? i->photo->owner()->failed(Data::PhotoSize::Large)
				: (!document->loading()
					&& ((document->status == FileDownloadFailed)
						|| document->cancelled()));
			if (ready(*i)) {
				i = _pending.erase(i);
			} else if (failed || (now - i->since > kGiveUpAfter)) {
				i = _pending.erase(i);
			} else {
				++i;
			}
		}
	}

	const not_null<Main::Session*> _session;
	std::vector<Pending> _pending;
	rpl::lifetime _lifetime;

};

[[nodiscard]] Saver &SaverFor(not_null<Main::Session*> session) {
	static auto savers = base::flat_map<
		not_null<Main::Session*>,
		std::unique_ptr<Saver>>();
	auto i = savers.find(session);
	if (i == end(savers)) {
		i = savers.emplace(session, std::make_unique<Saver>(session)).first;
		session->lifetime().add([=] {
			savers.remove(session);
		});
	}
	return *i->second;
}

void KeepMedia(not_null<HistoryItem*> item) {
	const auto media = item->media();
	const auto attached = media
		&& !media->webpage()
		&& !media->game()
		&& !media->invoice();
	const auto photo = attached ? media->photo() : nullptr;
	const auto document = attached ? media->document() : nullptr;
	if (!Extera::Bool(u"maw_deleted_media"_q)
		|| (!photo && !document)
		|| (document && document->sticker())
		|| (document && document->size > SizeLimit())
		|| !IsServerMsgId(item->id)) {
		return;
	}
	const auto session = &item->history()->session();
	const auto folder = MediaFolder(session, item->history()->peer->id);
	if (!QDir().mkpath(folder)) {
		return;
	}
	auto pending = Pending{
		.id = item->fullId(),
		.target = folder
			+ QString::number(item->id.bare)
			+ '.'
			+ (photo ? u"jpg"_q : Extension(document)),
		.since = crl::now(),
	};
	if (photo) {
		pending.photo = photo->createMediaView();
	} else {
		pending.document = document;
		pending.documentMedia = document->createMediaView();
	}
	SaverFor(session).add(std::move(pending));
}

[[nodiscard]] base::flat_map<MsgId, TimeId> DeletedTimes(
		not_null<Main::Session*> session,
		PeerId peerId) {
	auto result = base::flat_map<MsgId, TimeId>();
	auto file = QFile(TimesPath(session, peerId));
	if (file.open(QIODevice::ReadOnly)) {
		auto stream = QDataStream(&file);
		stream.setVersion(QDataStream::Qt_5_1);
		while (!stream.atEnd()) {
			auto id = qint64();
			auto date = qint32();
			stream >> id >> date;
			if (stream.status() != QDataStream::Ok) {
				break;
			}
			result.emplace(MsgId(id), TimeId(date));
		}
	}
	return result;
}

[[nodiscard]] QString DescribeDocument(const MTPDdocument &data) {
	auto kind = tr::lng_in_dlg_file(tr::now);
	auto name = QString();
	for (const auto &attribute : data.vattributes().v) {
		attribute.match([&](const MTPDdocumentAttributeFilename &data) {
			name = qs(data.vfile_name());
		}, [&](const MTPDdocumentAttributeVideo &data) {
			kind = data.is_round_message()
				? tr::lng_in_dlg_video_message(tr::now)
				: tr::lng_in_dlg_video(tr::now);
		}, [&](const MTPDdocumentAttributeAudio &data) {
			kind = data.is_voice()
				? tr::lng_in_dlg_audio(tr::now)
				: tr::lng_in_dlg_audio_file(tr::now);
		}, [&](const MTPDdocumentAttributeSticker &data) {
			kind = tr::lng_in_dlg_sticker(tr::now);
		}, [](const auto &) {
		});
	}
	auto result = kind;
	if (!name.isEmpty()) {
		result += u", "_q + name;
	}
	return result + u", "_q + Ui::FormatSizeText(data.vsize().v);
}

[[nodiscard]] QString DescribeMedia(const MTPMessageMedia &media) {
	return media.match([](const MTPDmessageMediaEmpty &) {
		return QString();
	}, [](const MTPDmessageMediaWebPage &) {
		return QString();
	}, [](const MTPDmessageMediaPhoto &) {
		return tr::lng_in_dlg_photo(tr::now);
	}, [](const MTPDmessageMediaDocument &data) {
		const auto document = data.vdocument();
		return (document && document->type() == mtpc_document)
			? DescribeDocument(document->c_document())
			: tr::lng_in_dlg_file(tr::now);
	}, [](const auto &) {
		return tr::lng_in_dlg_file(tr::now);
	});
}

[[nodiscard]] std::optional<Record> Parse(
		not_null<Main::Session*> session,
		MsgId id,
		const QByteArray &bytes) {
	if (bytes.isEmpty() || (bytes.size() % sizeof(mtpPrime))) {
		return std::nullopt;
	}
	auto buffer = mtpBuffer(bytes.size() / sizeof(mtpPrime));
	memcpy(buffer.data(), bytes.constData(), bytes.size());
	auto from = buffer.constData();
	auto message = MTPMessage();
	if (!message.read(from, from + buffer.size())
		|| message.type() != mtpc_message) {
		return std::nullopt;
	}
	const auto &data = message.c_message();
	const auto media = data.vmedia();
	return Record{
		.id = id,
		.from = data.vfrom_id()
			? peerFromMTP(*data.vfrom_id())
			: data.is_out()
			? session->userPeerId()
			: peerFromMTP(data.vpeer_id()),
		.date = data.vdate().v,
		.text = {
			qs(data.vmessage()),
			Api::EntitiesFromMTP(
				session,
				data.ventities().value_or_empty()),
		},
		.media = media ? DescribeMedia(*media) : QString(),
	};
}

[[nodiscard]] QString FormatDate(TimeId date) {
	return langDateTimeFull(base::unixtime::parse(date));
}

void OpenFile(const QString &path) {
	// A program from someone else's message is never started from here.
	if (Core::DetectNameType(path) == Core::NameType::Executable) {
		File::ShowInFolder(path);
	} else {
		File::Launch(path);
	}
}

void AddThumbnail(
		not_null<Ui::VerticalLayout*> container,
		const QString &path) {
	auto reader = QImageReader(path);
	reader.setAutoTransform(true);
	const auto size = reader.size();
	if (!size.isValid() || size.isEmpty()) {
		return;
	}
	const auto ratio = style::DevicePixelRatio();
	const auto width = st::boxWideWidth
		- st::boxRowPadding.left()
		- st::boxRowPadding.right();
	const auto scaled = size.scaled(
		size.boundedTo(QSize(
			width,
			style::ConvertScale(kThumbnailHeight)) * ratio),
		Qt::KeepAspectRatio).expandedTo(QSize(ratio, ratio));
	reader.setScaledSize(scaled);
	auto image = reader.read();
	if (image.isNull()) {
		return;
	}
	image.setDevicePixelRatio(ratio);
	const auto button = container->add(
		object_ptr<Ui::AbstractButton>(container),
		st::boxRowPadding);
	button->resize(image.width() / ratio, image.height() / ratio);
	button->paintRequest() | rpl::on_next([=, image = std::move(image)] {
		auto p = QPainter(button);
		p.drawImage(0, 0, image);
	}, button->lifetime());
	button->setClickedCallback([=] {
		OpenFile(path);
	});
}

void AddRecord(
		not_null<Ui::VerticalLayout*> container,
		not_null<Window::SessionController*> controller,
		PeerId peerId,
		const Record &record,
		TimeId deleted,
		const QString &path) {
	const auto session = &controller->session();
	const auto from = session->data().peerLoaded(record.from);
	const auto header = (from ? from->name() + u", "_q : QString())
		+ FormatDate(record.date);
	const auto link = container->add(
		object_ptr<Ui::LinkButton>(container, header),
		st::boxRowPadding);
	const auto id = record.id;
	link->setClickedCallback([=] {
		controller->showPeerHistory(
			peerId,
			Window::SectionShow::Way::Forward,
			id);
	});
	if (deleted) {
		container->add(
			object_ptr<Ui::FlatLabel>(
				container,
				tr::lng_maw_spy_deleted_at(
					tr::now,
					lt_date,
					FormatDate(deleted)),
				st::boxDividerLabel),
			st::boxRowPadding);
	}
	if (!record.text.text.isEmpty()) {
		const auto label = container->add(
			object_ptr<Ui::FlatLabel>(
				container,
				rpl::single(record.text),
				st::boxLabel),
			st::boxRowPadding);
		label->setSelectable(true);
	}
	if (!record.media.isEmpty()) {
		if (path.isEmpty()) {
			container->add(
				object_ptr<Ui::FlatLabel>(
					container,
					tr::lng_maw_spy_file_missing(
						tr::now,
						lt_file,
						record.media),
					st::boxDividerLabel),
				st::boxRowPadding);
		} else {
			AddThumbnail(container, path);
			const auto open = container->add(
				object_ptr<Ui::LinkButton>(container, record.media),
				st::boxRowPadding);
			open->setClickedCallback([=] { OpenFile(path); });
		}
	}
	Ui::AddSkip(container);
}

void DeletedBox(
		not_null<Ui::GenericBox*> box,
		not_null<Window::SessionController*> controller,
		PeerId peerId) {
	box->setTitle(tr::lng_maw_spy_deleted_title());
	box->setWidth(st::boxWideWidth);

	const auto session = &controller->session();
	struct State {
		std::vector<MsgId> ids; // The newest is the last.
		base::flat_map<MsgId, QString> files;
		base::flat_map<MsgId, TimeId> times;
	};
	const auto state = box->lifetime().make_state<State>();
	for (const auto &[id, bytes] : session->data().exteraDeletedFor(peerId)) {
		state->ids.push_back(id);
	}
	state->files = SavedFiles(session, peerId);
	state->times = DeletedTimes(session, peerId);

	const auto container = box->verticalLayout();
	const auto list = container->add(
		object_ptr<Ui::VerticalLayout>(container));
	const auto more = container->add(
		object_ptr<Ui::LinkButton>(
			container,
			tr::lng_maw_spy_show_more(tr::now)),
		st::boxRowPadding);
	const auto load = [=] {
		const auto &stored = session->data().exteraDeletedFor(peerId);
		for (auto added = 0; added != kPage && !state->ids.empty();) {
			const auto id = state->ids.back();
			state->ids.pop_back();
			const auto i = stored.find(id);
			const auto record = (i != end(stored))
				? Parse(session, id, i->second)
				: std::nullopt;
			if (!record) {
				continue;
			}
			const auto time = state->times.find(id);
			const auto file = state->files.find(id);
			AddRecord(
				list,
				controller,
				peerId,
				*record,
				(time != end(state->times)) ? time->second : TimeId(),
				(file != end(state->files)) ? file->second : QString());
			++added;
		}
		more->setVisible(!state->ids.empty());
	};
	more->setClickedCallback(load);
	load();
	if (!list->count()) {
		list->add(
			object_ptr<Ui::FlatLabel>(
				list,
				tr::lng_maw_spy_deleted_none(),
				st::boxLabel),
			st::boxRowPadding);
	} else {
		const auto clear = [=](Fn<void()> close) {
			session->data().exteraClearDeleted(peerId);
			close();
			box->closeBox();
		};
		box->addLeftButton(tr::lng_exd_ayu_clear_deleted_button(), [=] {
			controller->show(Ui::MakeConfirmBox({
				.text = tr::lng_maw_spy_clear_chat_sure(),
				.confirmed = crl::guard(box, clear),
				.confirmText = tr::lng_exd_ayu_clear_deleted_button(),
				.confirmStyle = &st::attentionBoxButton,
			}));
		}, st::attentionBoxButton);
	}
	box->addButton(tr::lng_close(), [=] { box->closeBox(); });
}

[[nodiscard]] rpl::event_stream<> &Cleared() {
	static auto result = rpl::event_stream<>();
	return result;
}

// There may be many files, so they are only moved away at once.
void RemoveInBackground(const QString &folder) {
	if (!QDir(folder).exists()) {
		return;
	}
	const auto trash = cWorkingDir()
		+ u"tdata/exd_deleted_trash/"_q
		+ QString::number(base::RandomValue<uint32>());
	QDir().mkpath(QFileInfo(trash).absolutePath());
	const auto moved = QDir().rename(folder, trash);
	crl::async([path = moved ? trash : folder] {
		QDir(path).removeRecursively();
	});
}

} // namespace

void KeepDeleted(not_null<HistoryItem*> item) {
	if (!IsServerMsgId(item->id)) {
		return;
	}
	const auto session = &item->history()->session();
	const auto path = TimesPath(session, item->history()->peer->id);
	QDir().mkpath(QFileInfo(path).absolutePath());
	auto file = QFile(path);
	if (file.open(QIODevice::WriteOnly | QIODevice::Append)) {
		auto stream = QDataStream(&file);
		stream.setVersion(QDataStream::Qt_5_1);
		stream << qint64(item->id.bare) << qint32(base::unixtime::now());
	}
	KeepMedia(item);
}

bool HasDeleted(not_null<PeerData*> peer) {
	return Extera::SaveDeleted()
		&& !peer->owner().exteraDeletedFor(peer->id).empty();
}

void ShowDeletedBox(
		not_null<Window::SessionController*> controller,
		not_null<PeerData*> peer) {
	controller->show(Box(DeletedBox, controller, peer->id));
}

void AddMessageMenuActions(
		not_null<Ui::PopupMenu*> menu,
		not_null<HistoryItem*> item) {
	const auto session = &item->history()->session();
	if (!item->media() || !session->data().exteraIsDeleted(item->fullId())) {
		return;
	}
	const auto path = SavedFile(item->fullId(), session);
	if (path.isEmpty()) {
		return;
	}
	menu->addAction(tr::lng_maw_spy_open_file(tr::now), [=] {
		OpenFile(path);
	}, &st::menuIconShowInFolder);
}

void Clear(not_null<Main::Session*> session) {
	SaverFor(session).clear();
	RemoveInBackground(Folder(session) + u"media"_q);
	crl::on_main(session, [] { Cleared().fire({}); });
}

void Clear(not_null<Main::Session*> session, PeerId peerId) {
	SaverFor(session).clear(peerId);
	RemoveInBackground(MediaFolder(session, peerId).chopped(1));
	QFile::remove(TimesPath(session, peerId));
	crl::on_main(session, [] { Cleared().fire({}); });
}

QString Folder(not_null<Main::Session*> session) {
	return cWorkingDir()
		+ u"tdata/exd_deleted/"_q
		+ QString::number(session->userId().bare)
		+ '/';
}

rpl::producer<QString> UsedSpaceText(not_null<Main::Session*> session) {
	const auto folder = Folder(session);
	return [=](auto consumer) {
		auto lifetime = rpl::lifetime();

		struct State : base::has_weak_ptr {
			rpl::event_stream<QString> text;
		};
		const auto state = lifetime.make_state<State>();
		state->text.events() | rpl::on_next([=](const QString &text) {
			consumer.put_next_copy(text);
		}, lifetime);
		consumer.put_next(QString());
		rpl::single(rpl::empty) | rpl::then(
			Cleared().events()
		) | rpl::on_next([=] {
			crl::async([folder, weak = base::make_weak(state)] {
				auto size = int64();
				auto iterator = QDirIterator(
					folder,
					QDir::Files,
					QDirIterator::Subdirectories);
				while (iterator.hasNext()) {
					iterator.next();
					size += iterator.fileInfo().size();
				}
				crl::on_main([=] {
					if (const auto strong = weak.get()) {
						strong->text.fire(Ui::FormatSizeText(size));
					}
				});
			});
		}, lifetime);
		return lifetime;
	};
}

} // namespace Maw::Spy
