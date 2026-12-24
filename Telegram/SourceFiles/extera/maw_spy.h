// Spy mode additions: files of deleted messages, the list of deleted
// messages of a chat and the used space. Follows the feature of NoxGram
// (https://github.com/levitskyyy/NoxGram) and AyuGram Desktop
// (https://github.com/AyuGram/AyuGramDesktop), licensed under GPLv3.
#pragma once

class HistoryItem;
class PeerData;

namespace Main {
class Session;
} // namespace Main

namespace Ui {
class PopupMenu;
} // namespace Ui

namespace Window {
class SessionController;
} // namespace Window

namespace Maw::Spy {

// Remembers when the message was deleted and keeps a copy of its file.
void KeepDeleted(not_null<HistoryItem*> item);

[[nodiscard]] bool HasDeleted(not_null<PeerData*> peer);
void ShowDeletedBox(
	not_null<Window::SessionController*> controller,
	not_null<PeerData*> peer);

void AddMessageMenuActions(
	not_null<Ui::PopupMenu*> menu,
	not_null<HistoryItem*> item);

// Only the files and times, the messages themselves are kept by the session.
void Clear(not_null<Main::Session*> session);
void Clear(not_null<Main::Session*> session, PeerId peerId);

[[nodiscard]] QString Folder(not_null<Main::Session*> session);
[[nodiscard]] rpl::producer<QString> UsedSpaceText(
	not_null<Main::Session*> session);

} // namespace Maw::Spy
