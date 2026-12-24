#include "extera/extera_plugin_trust.h"

#include "apiwrap.h"
#include "base/timer.h"
#include "extera/extera_badges.h"
#include "data/data_channel.h"
#include "data/data_document.h"
#include "data/data_peer.h"
#include "data/data_session.h"
#include "main/main_session.h"
#include "mtproto/facade.h"

#include "settings.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QDateTime>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkReply>
#include <QtNetwork/QNetworkRequest>
#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

namespace Extera::PluginTrust {
namespace {

constexpr auto kChunk = 512 * 1024;
constexpr auto kKpmBlockedChannel = 2189715950ULL;
constexpr auto kKpmCacheAge = 6 * 60 * 60;
constexpr auto kKpmPublicKey = "-----BEGIN PUBLIC KEY-----\n"
	"MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEA1sul8iqoFj4QVHIUTNAq\n"
	"cPz+tsrq9bYx3L6SkSddsU8bnWd/2SpRBthtKyLZ4hZoE58veOSBEPk34vL8qrMU\n"
	"rIfJ27l/Jdyr02Rkc0SiB4K6MHc8iT7s6QbzuW19/scAxxgPZ81kGlkyg7YrNoir\n"
	"f7/gakye9onlVBas66FlkqSQjvH1C8fgtsJIZMD48lR3GE7AC/fB2UAkT7PgFrn5\n"
	"0dqWFX7V0SlPraVx6VCLYltc7dfuyTMTz7V+kQbVWmCBGzgVMrYTwyST4B4twDTQ\n"
	"nEa4pnNsHjq35dxlouOfcZETEFXZVESENe3APy7UWAAkUsPY8cNXUZlOxwBjYi6D\n"
	"4QIDAQAB\n"
	"-----END PUBLIC KEY-----\n";

struct KpmSigned {
	QString id;
	QString version;
	QString signature;
};

struct KpmCache {
	base::flat_map<QString, KpmSigned> hashes;
	bool loaded = false;
	int64 stamp = 0;
	std::vector<Fn<void()>> waiting;
	bool fetching = false;
};

[[nodiscard]] KpmCache &Kpm() {
	static auto result = KpmCache();
	return result;
}

[[nodiscard]] QString KpmCachePath() {
	return cWorkingDir() + u"tdata/exd_kpm_store.json"_q;
}

void KpmParse(const QByteArray &data) {
	auto &cache = Kpm();
	cache.hashes.clear();
	const auto object = QJsonDocument::fromJson(data).object();
	for (auto i = object.begin(); i != object.end(); ++i) {
		const auto info = i.value().toObject();
		const auto add = [&](const QJsonObject &entry, const QString &version) {
			const auto hash = entry.value(u"hash"_q).toString().toLower();
			const auto signature = entry.value(u"signature"_q).toString();
			if (!hash.isEmpty() && !signature.isEmpty()) {
				cache.hashes[hash] = { i.key(), version, signature };
			}
		};
		add(info, info.value(u"version"_q).toString());
		const auto legacy = info.value(u"legacy_version"_q).toObject();
		for (auto j = legacy.begin(); j != legacy.end(); ++j) {
			add(j.value().toObject(), j.key());
		}
	}
}

void KpmLoadCache() {
	auto &cache = Kpm();
	if (cache.loaded) {
		return;
	}
	cache.loaded = true;
	auto file = QFile(KpmCachePath());
	if (file.open(QIODevice::ReadOnly)) {
		KpmParse(file.readAll());
		cache.stamp = QFileInfo(file).lastModified().toSecsSinceEpoch();
	}
}

[[nodiscard]] QStringList KpmStoreUrls() {
	return {
		u"https://git.kangel.xyz/KangelPlugins/Plugins-Store/raw/branch/main/store.json"_q,
		u"https://raw.githubusercontent.com/Kangel-Plugins/Plugins-Store/main/store.json"_q,
		u"https://codeberg.org/Kangel/Plugins-Store/raw/branch/main/store.json"_q,
		u"https://gitverse.ru/api/repos/bigfishtheory/Plugins-Store/raw/branch/main/store.json"_q,
	};
}

void KpmFetchStore(QStringList urls) {
	static auto manager = (QNetworkAccessManager*)nullptr;
	if (!manager) {
		manager = new QNetworkAccessManager();
	}
	const auto finish = [] {
		auto &cache = Kpm();
		cache.fetching = false;
		for (const auto &callback : base::take(cache.waiting)) {
			callback();
		}
	};
	if (urls.isEmpty()) {
		finish();
		return;
	}
	auto request = QNetworkRequest(QUrl(urls.takeFirst()));
	request.setRawHeader("User-Agent", "Mozilla/5.0");
	request.setTransferTimeout(15000);
	const auto reply = manager->get(request);
	QObject::connect(reply, &QNetworkReply::finished, [=] {
		reply->deleteLater();
		const auto data = (reply->error() == QNetworkReply::NoError)
			? reply->readAll()
			: QByteArray();
		if (data.isEmpty() || !QJsonDocument::fromJson(data).isObject()) {
			KpmFetchStore(urls);
			return;
		}
		KpmRemember(data);
		finish();
	});
}

[[nodiscard]] bool KpmFind(const QString &hash) {
	KpmLoadCache();
	const auto i = Kpm().hashes.find(hash.toLower());
	return (i != Kpm().hashes.end())
		&& KpmValid(i->second.id, i->second.version, hash.toLower(), i->second.signature);
}
constexpr auto kMaxSize = int64(8 * 1024 * 1024);
constexpr auto kMaxCandidates = 16;
constexpr auto kVerifyTimeout = 30 * crl::time(1000);
constexpr auto kForwardTimeout = 20 * crl::time(1000);

struct Verification {
	Main::Session *session = nullptr;
	QString hash;
	QString name;
	int64 size = 0;
	int pending = 0;
	bool finished = false;
	Fn<void(bool)> done;
	base::flat_set<DocumentId> checked;
	std::vector<mtpRequestId> requestIds;
	std::unique_ptr<base::Timer> timeout;
};

void CancelRequests(const std::shared_ptr<Verification> &state) {
	if (state->timeout) {
		state->timeout->cancel();
		state->timeout.reset();
	}
	if (const auto session = state->session) {
		auto ids = base::take(state->requestIds);
		for (const auto id : ids) {
			if (id) {
				session->api().request(id).cancel();
			}
		}
	} else {
		state->requestIds.clear();
	}
}

void Finish(const std::shared_ptr<Verification> &state, bool result) {
	if (state->finished) {
		return;
	}
	if (result || state->pending <= 0) {
		state->finished = true;
		CancelRequests(state);
		if (const auto done = base::take(state->done)) {
			done(result);
		}
	}
}

void ForceFinish(const std::shared_ptr<Verification> &state, bool result) {
	if (state->finished) {
		return;
	}
	state->finished = true;
	CancelRequests(state);
	if (const auto done = base::take(state->done)) {
		done(result);
	}
}

void Release(const std::shared_ptr<Verification> &state) {
	if (state->finished) {
		return;
	}
	--state->pending;
	Finish(state, false);
}

void Download(
		not_null<Main::Session*> session,
		const std::shared_ptr<Verification> &state,
		not_null<DocumentData*> document,
		int64 offset,
		QByteArray collected,
		Fn<void(QByteArray)> done) {
	if (state->finished || !state->session) {
		done(QByteArray());
		return;
	}
	auto location = MTPInputFileLocation();
	document->mtpInput().match([&](const MTPDinputDocument &data) {
		location = MTP_inputDocumentFileLocation(
			data.vid(),
			data.vaccess_hash(),
			data.vfile_reference(),
			MTP_string());
	}, [&](const MTPDinputDocumentEmpty &) {
	});
	if (location.type() != mtpc_inputDocumentFileLocation) {
		done(QByteArray());
		return;
	}
	const auto reqId = session->api().request(MTPupload_GetFile(
		MTP_flags(0),
		location,
		MTP_long(offset),
		MTP_int(kChunk)
	)).done([=](const MTPupload_File &result) mutable {
		if (state->finished || !state->session) {
			done(QByteArray());
			return;
		}
		auto part = QByteArray();
		auto cdnRedirect = false;
		result.match([&](const MTPDupload_file &data) {
			part = qba(data.vbytes());
		}, [&](const MTPDupload_fileCdnRedirect &) {
			cdnRedirect = true;
		});
		if (cdnRedirect) {
			done(QByteArray());
			return;
		}
		collected.append(part);
		if (collected.size() > state->size || collected.size() > kMaxSize) {
			done(QByteArray());
			return;
		}
		if (part.size() == kChunk) {
			if (collected.size() >= kMaxSize) {
				done(QByteArray());
				return;
			}
			Download(session, state, document, offset + kChunk, std::move(collected), std::move(done));
		} else {
			done(std::move(collected));
		}
	}).fail([=] {
		done(QByteArray());
	}).toDC(MTP::downloadDcId(document->exdDcId(), 0)).send();
	state->requestIds.push_back(reqId);
}

void CheckCandidate(
		not_null<Main::Session*> session,
		const std::shared_ptr<Verification> &state,
		not_null<DocumentData*> document) {
	if (state->finished
		|| !state->session
		|| int(state->checked.size()) >= kMaxCandidates
		|| state->checked.contains(document->id)
		|| document->size != state->size) {
		return;
	}
	state->checked.emplace(document->id);
	++state->pending;
	Download(session, state, document, 0, QByteArray(), [=](QByteArray bytes) {
		if (state->finished) {
			return;
		}
		const auto hash = QString::fromLatin1(QCryptographicHash::hash(
			bytes,
			QCryptographicHash::Sha256).toHex());
		if (!bytes.isEmpty() && bytes.size() == state->size && hash == state->hash) {
			Finish(state, true);
		} else {
			Release(state);
		}
	});
}

void Search(
		not_null<Main::Session*> session,
		const std::shared_ptr<Verification> &state,
		not_null<ChannelData*> channel,
		const QString &query) {
	if (state->finished || !state->session) {
		return;
	}
	using Flag = MTPmessages_Search::Flag;
	++state->pending;
	const auto reqId = session->api().request(MTPmessages_Search(
		MTP_flags(Flag(0)),
		channel->input(),
		MTP_string(query),
		MTP_inputPeerEmpty(),
		MTPInputPeer(),
		MTPVector<MTPReaction>(),
		MTPint(),
		MTP_inputMessagesFilterDocument(),
		MTP_int(0),
		MTP_int(0),
		MTP_int(0),
		MTP_int(0),
		MTP_int(100),
		MTP_int(0),
		MTP_int(0),
		MTP_long(0)
	)).done([=](const MTPmessages_Messages &result) {
		if (state->finished || !state->session) {
			return;
		}
		const auto owner = &session->data();
		result.match([](const MTPDmessages_messagesNotModified &) {
		}, [&](const auto &data) {
			owner->processUsers(data.vusers());
			owner->processChats(data.vchats());
			for (const auto &message : data.vmessages().v) {
				if (state->finished) {
					break;
				}
				message.match([&](const MTPDmessage &data) {
					const auto media = data.vmedia();
					if (!media) {
						return;
					}
					media->match([&](const MTPDmessageMediaDocument &data) {
						if (const auto document = data.vdocument()) {
							CheckCandidate(
								session,
								state,
								owner->processDocument(*document));
						}
					}, [](const auto &) {
					});
				}, [](const auto &) {
				});
			}
		});
		Release(state);
	}).fail([=] {
		Release(state);
	}).send();
	state->requestIds.push_back(reqId);
}

} // namespace

bool KpmValid(
		const QString &id,
		const QString &version,
		const QString &hash,
		const QString &signature) {
	const auto sign = QByteArray::fromBase64(signature.toLatin1());
	if (sign.isEmpty()) {
		return false;
	}
	const auto message = (id + ':' + version + ':' + hash).toUtf8();
	const auto bio = BIO_new_mem_buf(kKpmPublicKey, -1);
	if (!bio) {
		return false;
	}
	const auto key = PEM_read_bio_PUBKEY(bio, nullptr, nullptr, nullptr);
	BIO_free(bio);
	if (!key) {
		return false;
	}
	const auto context = EVP_MD_CTX_new();
	const auto ok = context
		&& (EVP_DigestVerifyInit(
			context,
			nullptr,
			EVP_sha256(),
			nullptr,
			key) == 1)
		&& (EVP_DigestVerify(
			context,
			reinterpret_cast<const unsigned char*>(sign.constData()),
			sign.size(),
			reinterpret_cast<const unsigned char*>(message.constData()),
			message.size()) == 1);
	if (context) {
		EVP_MD_CTX_free(context);
	}
	EVP_PKEY_free(key);
	return ok;
}

void KpmRemember(const QByteArray &store) {
	auto &cache = Kpm();
	cache.loaded = true;
	KpmParse(store);
	cache.stamp = QDateTime::currentSecsSinceEpoch();
	auto file = QFile(KpmCachePath());
	if (file.open(QIODevice::WriteOnly)) {
		file.write(store);
	}
}

void KpmCheck(const QString &sha256, Fn<void(bool)> done) {
	if (sha256.isEmpty()) {
		done(false);
		return;
	}
	if (KpmFind(sha256)) {
		done(true);
		return;
	}
	auto &cache = Kpm();
	const auto fresh = (QDateTime::currentSecsSinceEpoch() - cache.stamp)
		< kKpmCacheAge;
	if (fresh && !cache.hashes.empty()) {
		done(false);
		return;
	}
	cache.waiting.push_back([=] {
		done(KpmFind(sha256));
	});
	if (!cache.fetching) {
		cache.fetching = true;
		KpmFetchStore(KpmStoreUrls());
	}
}

bool IsKpmSigned(const QString &path) {
	return KpmFind(Sha256(path));
}

std::vector<Source> Sources() {
	auto result = std::vector<Source>{
		{ .id = 3914431400ULL, .username = u"MawGramPlugins"_q },
	};
	if (const auto remote = Extera::TrustedSources()) {
		for (const auto &source : *remote) {
			const auto exists = ranges::contains(
				result,
				source.id,
				&Source::id);
			if (!exists && source.id != kKpmBlockedChannel) {
				result.push_back({
					.id = source.id,
					.username = source.username,
				});
			}
		}
	}
	return result;
}

std::vector<uint64> TrustedChannels() {
	auto result = std::vector<uint64>();
	for (const auto &source : Sources()) {
		result.push_back(source.id);
	}
	return result;
}

DocumentId TrustedEmoji() {
	return Extera::BadgeTypeEmoji(u"trusted"_q);
}

bool IsTrustedChannel(not_null<PeerData*> peer) {
	if (!peer->isChannel()) {
		return false;
	}
	const auto bare = uint64(peerToChannel(peer->id).bare);
	return ranges::contains(TrustedChannels(), bare);
}

QString Sha256(const QString &path) {
	auto file = QFile(path);
	if (!file.open(QIODevice::ReadOnly)) {
		return QString();
	}
	auto hash = QCryptographicHash(QCryptographicHash::Sha256);
	if (!hash.addData(&file)) {
		return QString();
	}
	return QString::fromLatin1(hash.result().toHex());
}

void Verify(
		not_null<Main::Session*> session,
		const QString &path,
		Fn<void(bool)> done) {
	const auto info = QFileInfo(path);
	const auto state = std::make_shared<Verification>();
	state->session = session.get();
	state->hash = Sha256(path);
	state->name = info.fileName();
	state->size = info.size();
	state->done = std::move(done);
	if (state->hash.isEmpty() || state->size <= 0 || state->size > kMaxSize) {
		Finish(state, false);
		return;
	}
	if (Extera::IsTrustedHash(state->hash)) {
		Finish(state, true);
		return;
	}
	const auto weakState = std::weak_ptr<Verification>(state);
	session->lifetime().add([weakState] {
		if (const auto locked = weakState.lock()) {
			locked->session = nullptr;
			ForceFinish(locked, false);
		}
	});
	state->timeout = std::make_unique<base::Timer>([weakState] {
		if (const auto locked = weakState.lock()) {
			ForceFinish(locked, false);
		}
	});
	state->timeout->callOnce(kVerifyTimeout);

	if (KpmFind(state->hash)) {
		Finish(state, true);
		return;
	}
	++state->pending;
	KpmCheck(state->hash, [=](bool kpm) {
		if (kpm) {
			Finish(state, true);
		} else {
			Release(state);
		}
	});
	++state->pending;
	const auto query = info.completeBaseName();
	for (const auto &source : Sources()) {
		const auto id = ChannelId(source.id);
		if (const auto channel = session->data().channelLoaded(id)) {
			Search(session, state, channel, query);
			Search(session, state, channel, QString());
		} else if (!source.username.isEmpty()) {
			++state->pending;
			const auto reqId = session->api().request(MTPcontacts_ResolveUsername(
				MTP_flags(0),
				MTP_string(source.username),
				MTP_string()
			)).done([=](const MTPcontacts_ResolvedPeer &result) {
				if (state->finished || !state->session) {
					return;
				}
				session->data().processUsers(result.data().vusers());
				session->data().processChats(result.data().vchats());
				if (const auto channel = session->data().channelLoaded(id)) {
					Search(session, state, channel, query);
					Search(session, state, channel, QString());
				}
				Release(state);
			}).fail([=] {
				Release(state);
			}).send();
			state->requestIds.push_back(reqId);
		}
	}
	Release(state);
}

void VerifyForward(
		not_null<Main::Session*> session,
		not_null<ChannelData*> channel,
		MsgId id,
		DocumentId document,
		Fn<void(bool)> done) {
	struct ForwardState {
		Main::Session *session = nullptr;
		bool finished = false;
		mtpRequestId reqId = 0;
		Fn<void(bool)> done;
		std::unique_ptr<base::Timer> timeout;
	};
	const auto state = std::make_shared<ForwardState>();
	state->session = session.get();
	state->done = std::move(done);
	const auto finish = [](const std::shared_ptr<ForwardState> &s, bool found) {
		if (s->finished) {
			return;
		}
		s->finished = true;
		if (s->timeout) {
			s->timeout->cancel();
			s->timeout.reset();
		}
		if (s->session && s->reqId) {
			s->session->api().request(s->reqId).cancel();
			s->reqId = 0;
		}
		if (const auto cb = base::take(s->done)) {
			cb(found);
		}
	};
	const auto weakState = std::weak_ptr<ForwardState>(state);
	session->lifetime().add([weakState, finish] {
		if (const auto locked = weakState.lock()) {
			locked->session = nullptr;
			locked->reqId = 0;
			finish(locked, false);
		}
	});
	state->timeout = std::make_unique<base::Timer>([weakState, finish] {
		if (const auto locked = weakState.lock()) {
			finish(locked, false);
		}
	});
	state->timeout->callOnce(kForwardTimeout);

	state->reqId = session->api().request(MTPchannels_GetMessages(
		channel->inputChannel(),
		MTP_vector<MTPInputMessage>(
			1,
			MTP_inputMessageID(MTP_int(id.bare)))
	)).done([=](const MTPmessages_Messages &result) {
		if (state->finished) {
			return;
		}
		state->reqId = 0;
		auto found = false;
		result.match([](const MTPDmessages_messagesNotModified &) {
		}, [&](const auto &data) {
			for (const auto &message : data.vmessages().v) {
				message.match([&](const MTPDmessage &data) {
					const auto media = data.vmedia();
					if (!media) {
						return;
					}
					media->match([&](const MTPDmessageMediaDocument &data) {
						if (const auto original = data.vdocument()) {
							original->match([&](const MTPDdocument &data) {
								found = (DocumentId(data.vid().v) == document);
							}, [](const auto &) {
							});
						}
					}, [](const auto &) {
					});
				}, [](const auto &) {
				});
			}
		});
		finish(state, found);
	}).fail([=] {
		state->reqId = 0;
		finish(state, false);
	}).send();
}

} // namespace Extera::PluginTrust
