#include "extera/maw_links.h"

#include "extera/extera_config.h"
#include "ui/text/text_entity.h"

#include <QtCore/QUrl>

namespace Maw::Links {
namespace {

constexpr auto kMaxLength = 16 * 1024;

[[nodiscard]] bool IsHost(const QString &host, const QString &domain) {
	return (host == domain) || host.endsWith('.' + domain);
}

[[nodiscard]] bool IsTracking(const QString &name, const QString &host) {
	static const auto names = base::flat_set<QString>{
		u"fbclid"_q, u"gclid"_q, u"gclsrc"_q, u"dclid"_q, u"gbraid"_q,
		u"wbraid"_q, u"msclkid"_q, u"twclid"_q, u"yclid"_q, u"ysclid"_q,
		u"ttclid"_q, u"mc_cid"_q, u"mc_eid"_q, u"igshid"_q, u"igsh"_q,
		u"_openstat"_q,
	};
	if (name.startsWith(u"utm_"_q) || names.contains(name)) {
		return true;
	}
	// A short name is only safe to remove where its meaning is known.
	return (name == u"si"_q)
		&& (IsHost(host, u"youtube.com"_q)
			|| IsHost(host, u"youtu.be"_q)
			|| IsHost(host, u"spotify.com"_q));
}

// Any change breaks a signed link.
[[nodiscard]] bool IsSignature(const QString &name) {
	return (name == u"signature"_q)
		|| (name == u"sig"_q)
		|| (name == u"sign"_q)
		|| (name == u"hmac"_q)
		|| name.startsWith(u"x-amz-"_q)
		|| name.startsWith(u"x-goog-"_q);
}

} // namespace

QString StripTracking(const QString &original) {
	const auto start = original.indexOf('?');
	if (start < 0 || original.size() > kMaxLength) {
		return original;
	}
	const auto parsed = QUrl(original.contains(u"://"_q)
		? original
		: (u"https://"_q + original));
	const auto scheme = parsed.scheme().toLower();
	if (!parsed.isValid()
		|| parsed.host().isEmpty()
		|| !parsed.userInfo().isEmpty()
		|| (scheme != u"https"_q && scheme != u"http"_q)) {
		return original;
	}
	const auto hash = original.indexOf('#');
	if (hash >= 0 && hash < start) {
		return original;
	}
	const auto till = (hash < 0) ? original.size() : hash;
	const auto host = parsed.host().toLower();
	auto kept = QStringList();
	auto changed = false;
	const auto query = QStringView(original).mid(
		start + 1,
		till - start - 1);
	for (const auto part : query.split('&')) {
		const auto equals = part.indexOf('=');
		const auto name = QUrl::fromPercentEncoding(
			((equals < 0) ? part : part.left(equals)).toUtf8()).toLower();
		if (IsSignature(name)) {
			return original;
		} else if (IsTracking(name, host)) {
			changed = true;
		} else {
			kept.push_back(part.toString());
		}
	}
	return !changed
		? original
		: (original.left(start)
			+ (kept.isEmpty() ? QString() : ('?' + kept.join('&')))
			+ original.mid(till));
}

QString Clean(const QString &url) {
	return Extera::Bool(u"maw_strip_tracking"_q) ? StripTracking(url) : url;
}

QString CleanText(const QString &text) {
	if (!text.contains('?') || !Extera::Bool(u"maw_strip_tracking"_q)) {
		return text;
	}
	const auto parsed = TextUtilities::ParseEntities(text, TextParseLinks);
	if (parsed.text != text) {
		return text;
	}
	auto result = text;
	for (auto i = parsed.entities.size(); i != 0;) {
		const auto &entity = parsed.entities[--i];
		if (entity.type() == EntityType::Url) {
			const auto url = text.mid(entity.offset(), entity.length());
			const auto clean = StripTracking(url);
			if (clean != url) {
				result.replace(entity.offset(), entity.length(), clean);
			}
		}
	}
	return result;
}

} // namespace Maw::Links
