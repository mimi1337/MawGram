// Removes tracking parameters from links. Follows the feature of SereinGram
// (https://github.com/eltavine/SereinGram), licensed under GPLv3.
#pragma once

namespace Maw::Links {

[[nodiscard]] QString StripTracking(const QString &url);

// These check the setting.
[[nodiscard]] QString Clean(const QString &url);
[[nodiscard]] QString CleanText(const QString &text);

} // namespace Maw::Links
