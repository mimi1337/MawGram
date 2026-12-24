// Ghost mode helpers: exact read receipts, exceptions and send options.
// Scheduled and silent sending and the story question follow NoxGram
// (https://github.com/levitskyyy/NoxGram), chat exceptions and reading till
// a message follow SereinGram (https://github.com/eltavine/SereinGram),
// all of them are licensed under GPLv3.
#pragma once

class History;
class HistoryItem;
class PeerData;

namespace Api {
struct SendOptions;
} // namespace Api

namespace Data {
class Story;
} // namespace Data

namespace Window {
class SessionController;
} // namespace Window

namespace Maw::Ghost {

// A chat with an exception works as if the ghost mode was off.
[[nodiscard]] bool IsException(not_null<const PeerData*> peer);
void SetException(not_null<const PeerData*> peer, bool exception);
[[nodiscard]] rpl::producer<int> ExceptionsCountValue();
void ShowExceptionsBox(not_null<Window::SessionController*> controller);

[[nodiscard]] bool HidesRead(not_null<const PeerData*> peer);
[[nodiscard]] bool HidesTyping(not_null<const PeerData*> peer);
[[nodiscard]] bool HidesStories(not_null<const PeerData*> peer);

// Sends one read receipt while the ghost mode hides them. Nothing is left
// behind that could let a later receipt through.
void ReadOnServer(not_null<History*> history);
void ReadOnServer(not_null<HistoryItem*> item);
void ReadAfterSending(not_null<HistoryItem*> sent);

[[nodiscard]] bool SendSilently(not_null<const PeerData*> peer);
void ApplyScheduling(
	not_null<History*> history,
	Api::SendOptions &options);

// An upload may take longer than the delay, so it is counted again.
void RefreshScheduling(
	not_null<History*> history,
	Api::SendOptions &options);

[[nodiscard]] bool PromptBeforeStory(not_null<Data::Story*> story);

} // namespace Maw::Ghost
