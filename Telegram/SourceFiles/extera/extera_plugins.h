#pragma once

#include "ui/text/text_entity.h"

#include <QtCore/QJsonValue>
#include <QtCore/QJsonObject>
#include <QtCore/QJsonArray>

class History;
class HistoryItem;
class PeerData;
class QImage;

namespace Ui {
class PopupMenu;
} // namespace Ui

namespace Extera::Plugins {

inline constexpr auto kSdkVersion = "1.4.6.5";

// exDesktop release whose plugin API this engine provides, plugins compare
// __desktop_min_version__ with it and not with the MawGram version.
inline constexpr auto kEngineVersion = "7.5.3.1";

enum class SendStrategy {
	Default,
	Cancel,
	Modify,
};

struct SendResult {
	SendStrategy strategy = SendStrategy::Default;
	QString text;
	EntitiesInText entities;
	bool quote = false;
};

struct MenuItem {
	QString id;
	QString text;
	QString icon;
};

void Start();
void Shutdown();
void TrimMemory(bool aggressive);
int ExportAll(const QString &folder);

[[nodiscard]] bool Available();
[[nodiscard]] bool IsPluginFile(const QString &path);
[[nodiscard]] bool Started();
[[nodiscard]] QJsonArray ProfileRows(
	int64 dialogId,
	const QString &phone,
	const QString &username,
	const QString &bio,
	const QString &birthday = QString(),
	const QString &peerId = QString());
[[nodiscard]] QString RuntimeError();

[[nodiscard]] QJsonValue Call(
	const QString &method,
	const QJsonObject &args = QJsonObject());

QJsonValue SandboxQuery(
	const QString &method,
	const QString &first,
	const QString &second = QString(),
	const QString &third = QString(),
	const QStringList &paths = QStringList());

[[nodiscard]] bool Bypassing();
[[nodiscard]] SendResult OnSendMessage(
	not_null<History*> history,
	const QString &text,
	MsgId replyTo);

[[nodiscard]] std::vector<MenuItem> MenuItems(const QString &type);
void ClickMenuItem(const QString &id, QJsonObject context);

void NotifyNewMessage(not_null<HistoryItem*> item);
void NotifyMessageRemoved(not_null<HistoryItem*> item);
void NotifyAppEvent(const QString &name);
void NotifyScreen(const QString &screen, int64 dialogId);
[[nodiscard]] bool InterceptLocalUrl(const QString &url);
[[nodiscard]] bool InterceptUrl(const QString &url);
[[nodiscard]] bool InterceptFileOpen(const QString &path, HistoryItem *item);
[[nodiscard]] bool HasUiHook(const QString &kind);
[[nodiscard]] int UiHookGeneration();
[[nodiscard]] QJsonObject ChatHeaderLayout(PeerData *peer, QJsonObject input);
void NotifyPlayback(
    bool voice,
    HistoryItem *item,
    uint64 documentId,
    int64 position,
    int64 duration,
    bool paused,
    bool stopped);
[[nodiscard]] std::optional<int64> PlaylistNeighbor(HistoryItem *item, int delta, bool shuffle, bool repeat);
[[nodiscard]] std::optional<double> FilterPlayerSeek(
    HistoryItem *item,
    double progress);
void NotifyPlayerShown(bool shown);
[[nodiscard]] QJsonObject UpdatePlayerLayout(QJsonObject layout);
[[nodiscard]] bool PlayerTouch(QJsonObject event);
[[nodiscard]] QJsonObject PlayerDisplay(
    const QString &title,
    const QString &performer,
    int64 positionMs,
    int64 durationMs,
    bool trackChanged);
void RegisterComposeField(
	QObject *guard,
	Fn<QString()> get,
	Fn<void(const QString&, bool)> set,
		Fn<QJsonObject()> state,
		Fn<bool(const QString&, int64)> action);
[[nodiscard]] std::vector<std::pair<int, QString>> PlayerMenuItems();
void PlayerMenuClick(int id);
[[nodiscard]] std::optional<QString> UiHookText(
	const QString &kind,
	HistoryItem *item,
	PeerData *peer,
	const QString &text);
[[nodiscard]] const QImage *UiHookAvatar(PeerData *peer);
[[nodiscard]] TextWithEntities VoiceTranscription(
	not_null<HistoryItem*> item,
	const QString &text);
[[nodiscard]] bool InterceptClientEvent(
	const QString &kind,
	HistoryItem *item,
	QJsonObject args = QJsonObject());
void FillSendMenuExtra(not_null<Ui::PopupMenu*> menu);

[[nodiscard]] int64 DialogId(not_null<PeerData*> peer);
[[nodiscard]] bool IsTrustedSource(not_null<PeerData*> peer);

[[nodiscard]] rpl::producer<> listChanges();
[[nodiscard]] rpl::producer<QString> settingsChanges();
[[nodiscard]] rpl::producer<> FilterTabsChanges();
[[nodiscard]] QJsonObject FilterTabsEvent(QJsonObject args);
[[nodiscard]] rpl::producer<QJsonObject> ViewerCommands();
[[nodiscard]] QJsonArray ViewerEvent(QJsonObject args, HistoryItem *item = nullptr);
[[nodiscard]] rpl::producer<QJsonObject> MentionUpdates();
[[nodiscard]] QJsonObject MentionEvent(const QJsonObject &args);
void notifyListChanged();

} // namespace Extera::Plugins
