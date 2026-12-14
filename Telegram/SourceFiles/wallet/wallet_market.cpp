/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "wallet/wallet_market.h"

#include "base/flat_map.h"
#include "base/flat_set.h"
#include "base/unixtime.h"
#include "gram/api/gram_api_request.h"
#include "lang/lang_instance.h"
#include "main/main_app_config.h"
#include "main/main_session.h"
#include "ui/image/image_prepare.h"
#include "ui/painter.h"
#include "styles/style_basic.h"
#include "wallet/wallet_api.h"
#include "wallet/wallet_session.h"

#include <QtCore/QRegularExpression>
#include <QtCore/QVariant>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QPointer>
#include <QtGui/QPainter>
#include <QtGui/QPainterPath>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkReply>
#include <QtNetwork/QNetworkRequest>

#include <cmath>

namespace Wallet::Tokens {
namespace {

// Read-only public gramcore routes (nginx on gramanalyzer.xyz, rate limited):
//   /gc/v1/token/<ca>               -> market snapshot (mode=fast)
//   /gc/ohlcv/<pool>/<minute|hour|day>?aggregate=&limit=&token=&currency=usd
constexpr auto kMarketBase = "https://gramanalyzer.xyz/gc"_cs;
constexpr auto kTokenCacheTtl = crl::time(30'000);
constexpr auto kChartCacheTtl = crl::time(60'000);
constexpr auto kHttpTimeout = 20'000;

struct CachedToken {
	TokenMeta meta;
	TokenMarket market;
	QString pool;
	crl::time received = 0;
};

struct CachedChart {
	std::vector<ChartPoint> points;
	crl::time received = 0;
};

struct PendingToken {
	std::vector<Fn<void(TokenMeta, TokenMarket)>> done;
	std::vector<Fn<void()>> fail;
};

template <typename Item>
using PendingLists = base::flat_map<
	QString,
	std::vector<Fn<void(std::vector<Item>)>>>;

template <typename Item>
void Deliver(
		PendingLists<Item> &pending,
		const QString &key,
		std::vector<Item> list) {
	auto callbacks = base::take(pending[key]);
	pending.remove(key);
	for (auto i = 0; i < int(callbacks.size()); ++i) {
		if (i + 1 == callbacks.size()) {
			callbacks[i](std::move(list));
		} else {
			callbacks[i](list);
		}
	}
}

struct State {
	explicit State(not_null<Main::Session*> session) : api(session) {
	}

	Api api;
	PendingLists<Activity> pendingActivity;
	QString activityAccount;
	std::vector<Activity> activity;
	crl::time activityAt = 0;
	PendingLists<ChartPoint> pendingCharts;
	PendingLists<TokenSearchResult> pendingSearches;
	PendingLists<TokenBalance> pendingBalances;
	base::flat_map<QString, CachedToken> tokens;
	base::flat_map<QString, PendingToken> pendingTokens;
	base::flat_map<QString, CachedChart> charts;
	base::flat_map<QString, QString> imageUrls;
	base::flat_map<QString, QImage> images;
	base::flat_map<QString, std::vector<Fn<void(QImage)>>> pendingImages;
	base::flat_map<
		QString,
		std::pair<std::vector<TokenSearchResult>, crl::time>> searches;

	base::flat_set<QString> verified;
	bool verifiedLoaded = false;
	bool verifiedLoading = false;
	crl::time verifiedFailedAt = 0;
	std::vector<Fn<void()>> verifiedWaiters;
	rpl::event_stream<> verifiedReady;
};

base::flat_map<not_null<Main::Session*>, std::unique_ptr<State>> States;

[[nodiscard]] State &Lookup(not_null<Main::Session*> session) {
	const auto i = States.find(session);
	if (i != end(States)) {
		return *i->second;
	}
	auto &result = States.emplace(
		session,
		std::make_unique<State>(session)).first->second;
	session->lifetime().add([=] {
		States.remove(session);
	});
	return *result;
}

[[nodiscard]] QNetworkAccessManager &Network() {
	// Leaked on purpose: destroying it after QApplication is gone crashes.
	static const auto manager = new QNetworkAccessManager();
	return *manager;
}

void HttpGet(
		const QString &url,
		Fn<void(QByteArray)> done,
		Fn<void()> fail,
		int timeout = kHttpTimeout) {
	auto request = QNetworkRequest(QUrl(url));
	request.setHeader(
		QNetworkRequest::UserAgentHeader,
		u"TelegramDesktop-GramWallet"_q);
	request.setTransferTimeout(timeout);
	request.setAttribute(
		QNetworkRequest::RedirectPolicyAttribute,
		QNetworkRequest::NoLessSafeRedirectPolicy);
	const auto reply = Network().get(request);
	QObject::connect(reply, &QNetworkReply::finished, [=] {
		reply->deleteLater();
		const auto status = reply->attribute(
			QNetworkRequest::HttpStatusCodeAttribute).toInt();
		if (reply->error() != QNetworkReply::NoError
			|| status < 200
			|| status >= 300) {
			if (fail) {
				fail();
			}
			return;
		}
		done(reply->readAll());
	});
}

void HttpPost(
		const QString &url,
		const QByteArray &body,
		Fn<void(QByteArray)> done,
		Fn<void()> fail) {
	auto request = QNetworkRequest(QUrl(url));
	request.setHeader(
		QNetworkRequest::UserAgentHeader,
		u"TelegramDesktop-GramWallet"_q);
	request.setHeader(
		QNetworkRequest::ContentTypeHeader,
		u"application/json"_q);
	request.setTransferTimeout(kHttpTimeout);
	const auto reply = Network().post(request, body);
	QObject::connect(reply, &QNetworkReply::finished, [=] {
		reply->deleteLater();
		const auto status = reply->attribute(
			QNetworkRequest::HttpStatusCodeAttribute).toInt();
		if (reply->error() != QNetworkReply::NoError
			|| status < 200
			|| status >= 300) {
			if (fail) {
				fail();
			}
			return;
		}
		done(reply->readAll());
	});
}

[[nodiscard]] uint16 Crc16(const QByteArray &data) {
	auto crc = uint32(0);
	for (const auto ch : data) {
		crc ^= (uint32(uchar(ch)) << 8);
		for (auto i = 0; i != 8; ++i) {
			crc = (crc & 0x8000) ? ((crc << 1) ^ 0x1021) : (crc << 1);
		}
	}
	return uint16(crc & 0xFFFF);
}

[[nodiscard]] QString Friendly(int workchain, const QByteArray &hash) {
	auto data = QByteArray();
	data.reserve(36);
	data.append(char(0x11)); // bounceable, mainnet
	data.append(char(int8(workchain)));
	data.append(hash);
	const auto crc = Crc16(data);
	data.append(char(crc >> 8));
	data.append(char(crc & 0xFF));
	return QString::fromLatin1(data.toBase64(
		QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals));
}

[[nodiscard]] double JsonNumber(const QJsonValue &value) {
	if (value.isDouble()) {
		return value.toDouble();
	} else if (value.isString()) {
		auto ok = false;
		const auto result = value.toString().toDouble(&ok);
		return ok ? result : 0.;
	}
	return 0.;
}

[[nodiscard]] double GramUsd(not_null<Main::Session*> session) {
	return session->appConfig().get<float64>(u"ton_usd_rate"_q, 0.);
}

[[nodiscard]] TokenMeta NativeMeta() {
	return {
		.master = QString::fromLatin1(kGramMaster),
		.symbol = u"GRAM"_q,
		.name = u"Gram"_q,
		.decimals = 9,
	};
}

[[nodiscard]] std::optional<CachedToken> ParseMarketToken(
		const QString &master,
		const QByteArray &json) {
	const auto document = QJsonDocument::fromJson(json);
	const auto token = document.object().value(u"token"_q).toObject();
	if (token.isEmpty()) {
		return std::nullopt;
	}
	auto result = CachedToken();
	result.meta = TokenMeta{
		.master = master,
		.symbol = token.value(u"symbol"_q).toString(),
		.name = token.value(u"name"_q).toString(),
		.decimals = token.value(u"decimals"_q).toInt(9),
		.imageUrl = token.value(u"image_url"_q).toString(),
	};
	if (result.meta.symbol.isEmpty() && result.meta.name.isEmpty()) {
		return std::nullopt;
	}
	result.market = TokenMarket{
		.priceUsd = JsonNumber(token.value(u"price_usd"_q)),
		.priceGram = JsonNumber(token.value(u"price_ton"_q)),
		.change24hPct = JsonNumber(token.value(u"price_change_24h"_q)),
		.mcapUsd = JsonNumber(token.value(u"fdv"_q)),
		.holders = int(JsonNumber(token.value(u"total_holders"_q))),
	};
	result.market.valid = (result.market.priceUsd > 0.);
	const auto isBonding = token.value(u"is_bonding"_q).toBool();
	const auto completed = token.value(u"curve_completed"_q).toBool();
	result.market.bonding = isBonding && !completed;
	if (isBonding) {
		result.market.pad = token.value(u"is_topblast_v2"_q).toBool()
			? u"topblast_v2"_q
			: token.value(u"dex"_q).toString();
		result.market.bondingProgress = std::clamp(
			JsonNumber(token.value(u"bonding_progress"_q)),
			0.,
			100.);
		result.market.bondingCollected = JsonNumber(
			token.value(u"bonding_collected"_q));
		result.market.bondingTarget = JsonNumber(
			token.value(u"bonding_target"_q));
	}
	result.pool = token.value(u"pair_address"_q).toString();
	result.received = crl::now();
	return result;
}

// Metadata only, through the toncenter proxy, when gramcore is unreachable.
void RequestMasterFallback(
		not_null<Main::Session*> session,
		const QString &master,
		Fn<void(std::optional<CachedToken>)> done) {
	auto &state = Lookup(session);
	state.api.request({
		.post = false,
		.endpoint = u"/api/v3/jetton/masters"_q,
		.query = u"address="_q
			+ Gram::ApiDetails::PercentEncoded(master)
			+ u"&limit=1"_q,
	}, [=](const QByteArray &json) {
		const auto document = QJsonDocument::fromJson(json);
		const auto list = document.object().value(
			u"jetton_masters"_q).toArray();
		if (list.isEmpty()) {
			done(std::nullopt);
			return;
		}
		const auto entry = list.first().toObject();
		const auto content = entry.value(u"jetton_content"_q).toObject();
		auto result = CachedToken();
		result.meta = TokenMeta{
			.master = master,
			.symbol = content.value(u"symbol"_q).toString(),
			.name = content.value(u"name"_q).toString(),
			.decimals = content.value(u"decimals"_q).toString().toInt(),
			.imageUrl = content.value(u"image"_q).toString(),
		};
		if (!result.meta.decimals
			&& !content.contains(u"decimals"_q)) {
			result.meta.decimals = 9;
		}
		result.received = crl::now();
		done(result);
	}, [=](const Gram::ApiError &) {
		done(std::nullopt);
	});
}

void FinishToken(
		not_null<Main::Session*> session,
		const QString &master,
		std::optional<CachedToken> token) {
	auto &state = Lookup(session);
	const auto i = state.pendingTokens.find(master);
	if (i == end(state.pendingTokens)) {
		return;
	}
	auto pending = std::move(i->second);
	state.pendingTokens.erase(i);
	if (token) {
		if (master == QString::fromLatin1(kUsdtMaster)) {
			token->meta.symbol = u"USDT"_q;
			token->meta.decimals = 6;
		}
		state.tokens[master] = *token;
		for (const auto &callback : pending.done) {
			callback(token->meta, token->market);
		}
	} else {
		for (const auto &callback : pending.fail) {
			if (callback) {
				callback();
			}
		}
	}
}

[[nodiscard]] QString ChartKey(const QString &master, ChartRange range) {
	return master + u':' + QString::number(int(range));
}

} // namespace

bool IsNative(const QString &master) {
	return master.isEmpty() || (master == QLatin1String(kGramMaster));
}

QString NormalizeAddress(const QString &text) {
	const auto trimmed = text.trimmed();
	if (trimmed == QLatin1String(kGramMaster)) {
		return trimmed;
	}
	const auto colon = trimmed.indexOf(':');
	if (colon > 0) {
		auto ok = false;
		const auto workchain = trimmed.left(colon).toInt(&ok);
		const auto hex = trimmed.mid(colon + 1);
		if (!ok || hex.size() != 64) {
			return QString();
		}
		const auto hash = QByteArray::fromHex(hex.toLatin1());
		return (hash.size() == 32) ? Friendly(workchain, hash) : QString();
	}
	if (trimmed.size() != 48) {
		return QString();
	}
	auto copy = trimmed.toLatin1();
	copy.replace('+', '-').replace('/', '_');
	const auto decoded = QByteArray::fromBase64(
		copy,
		QByteArray::Base64UrlEncoding);
	if (decoded.size() != 36) {
		return QString();
	}
	const auto crc = Crc16(decoded.left(34));
	if (uchar(decoded[34]) != (crc >> 8) || uchar(decoded[35]) != (crc & 0xFF)) {
		return QString();
	}
	return Friendly(int(int8(decoded[1])), decoded.mid(2, 32));
}

void RequestToken(
		not_null<Main::Session*> session,
		const QString &master,
		Fn<void(TokenMeta, TokenMarket)> done,
		Fn<void()> fail) {
	if (IsNative(master)) {
		const auto usd = GramUsd(session);
		done(NativeMeta(), TokenMarket{
			.priceUsd = usd,
			.priceGram = 1.,
			.valid = (usd > 0.),
		});
		return;
	}
	const auto address = NormalizeAddress(master);
	if (address.isEmpty()) {
		if (fail) {
			fail();
		}
		return;
	}
	auto &state = Lookup(session);
	const auto cached = state.tokens.find(address);
	if (cached != end(state.tokens)
		&& (crl::now() - cached->second.received) < kTokenCacheTtl) {
		done(cached->second.meta, cached->second.market);
		return;
	}
	auto &pending = state.pendingTokens[address];
	const auto first = pending.done.empty() && pending.fail.empty();
	pending.done.push_back(std::move(done));
	pending.fail.push_back(std::move(fail));
	if (!first) {
		return;
	}
	const auto weak = base::make_weak(session.get());
	HttpGet(
		kMarketBase.utf16() + u"/v1/token/"_q + address,
		[=](QByteArray json) {
			if (const auto strong = weak.get()) {
				if (auto token = ParseMarketToken(address, json)) {
					FinishToken(strong, address, std::move(token));
				} else {
					RequestMasterFallback(strong, address, [=](auto token) {
						if (const auto strong = weak.get()) {
							FinishToken(strong, address, std::move(token));
						}
					});
				}
			}
		},
		[=] {
			if (const auto strong = weak.get()) {
				RequestMasterFallback(strong, address, [=](auto token) {
					if (const auto strong = weak.get()) {
						FinishToken(strong, address, std::move(token));
					}
				});
			}
		});
}

void RequestChart(
		not_null<Main::Session*> session,
		const QString &master,
		ChartRange range,
		Fn<void(std::vector<ChartPoint>)> done) {
	const auto address = NormalizeAddress(master);
	if (IsNative(master) || address.isEmpty()) {
		done({});
		return;
	}
	auto &state = Lookup(session);
	const auto key = ChartKey(address, range);
	const auto cached = state.charts.find(key);
	if (cached != end(state.charts)
		&& (crl::now() - cached->second.received) < kChartCacheTtl) {
		done(cached->second.points);
		return;
	}
	auto &waiting = state.pendingCharts[key];
	waiting.push_back(std::move(done));
	if (waiting.size() > 1) {
		return;
	}
	const auto weak = base::make_weak(session.get());
	const auto span = [&] {
		switch (range) {
		case ChartRange::Day: return 86400;
		case ChartRange::Week: return 7 * 86400;
		case ChartRange::Month: return 30 * 86400;
		}
		Unexpected("Range in RequestChart.");
	}();
	const auto remember = [=](std::vector<ChartPoint> points) {
		if (const auto strong = weak.get()) {
			auto &cache = Lookup(strong);
			if (!points.empty()) {
				cache.charts[key] = CachedChart{
					.points = points,
					.received = crl::now(),
				};
			}
			Deliver(cache.pendingCharts, key, std::move(points));
		}
	};
	// Tokens on a launchpad curve have no DEX pool: gramcore builds their
	// price line from the curve trades.
	const auto loadCurve = [=] {
		const auto since = int64(base::unixtime::now()) - span;
		HttpGet(
			kMarketBase.utf16() + u"/v1/chart/"_q + address,
			[=](QByteArray json) {
				const auto list = QJsonDocument::fromJson(json).object()
					.value(u"pts"_q).toArray();
				auto points = std::vector<ChartPoint>();
				points.reserve(list.size());
				for (const auto &entry : list) {
					const auto point = entry.toObject();
					const auto time = int64(JsonNumber(point.value(u"t"_q)));
					const auto close = JsonNumber(point.value(u"c"_q));
					if (time >= since && close > 0.) {
						points.push_back({ .time = time, .usd = close });
					}
				}
				ranges::sort(points, ranges::less(), &ChartPoint::time);
				remember(std::move(points));
			},
			[=] { remember({}); });
	};
	const auto load = [=](const QString &pool) {
		if (pool.isEmpty()) {
			loadCurve();
			return;
		}
		const auto [tf, aggregate, limit, span] = [&] {
			switch (range) {
			case ChartRange::Day:
				return std::make_tuple(u"minute"_q, 15, 96, 86400);
			case ChartRange::Week:
				return std::make_tuple(u"hour"_q, 2, 84, 7 * 86400);
			case ChartRange::Month:
				return std::make_tuple(u"hour"_q, 6, 120, 30 * 86400);
			}
			Unexpected("Range in RequestChart.");
		}();
		const auto url = kMarketBase.utf16()
			+ u"/ohlcv/"_q + pool + u'/' + tf
			+ u"?aggregate="_q + QString::number(aggregate)
			+ u"&limit="_q + QString::number(limit)
			+ u"&token="_q + address
			+ u"&currency=usd"_q;
		const auto since = int64(base::unixtime::now()) - span;
		HttpGet(url, [=](QByteArray json) {
			const auto list = QJsonDocument::fromJson(json).object()
				.value(u"data"_q).toObject()
				.value(u"attributes"_q).toObject()
				.value(u"ohlcv_list"_q).toArray();
			auto points = std::vector<ChartPoint>();
			points.reserve(list.size());
			for (const auto &entry : list) {
				const auto row = entry.toArray();
				if (row.size() < 5) {
					continue;
				}
				const auto time = int64(JsonNumber(row[0]));
				const auto close = JsonNumber(row[4]);
				if (time >= since && close > 0.) {
					points.push_back({ .time = time, .usd = close });
				}
			}
			ranges::sort(points, ranges::less(), &ChartPoint::time);
			if (points.empty()) {
				loadCurve();
				return;
			}
			remember(std::move(points));
		}, [=] {
			loadCurve();
		});
	};
	const auto token = state.tokens.find(address);
	if (token != end(state.tokens)) {
		load(token->second.pool);
		return;
	}
	RequestToken(session, address, [=](TokenMeta, TokenMarket) {
		if (const auto strong = weak.get()) {
			const auto &tokens = Lookup(strong).tokens;
			const auto i = tokens.find(address);
			load((i != end(tokens)) ? i->second.pool : QString());
		}
	}, [=] {
		loadCurve();
	});
}

void RequestTokenImage(
		not_null<Main::Session*> session,
		const QString &master,
		int size,
		Fn<void(QImage)> done) {
	const auto ratio = style::DevicePixelRatio();
	const auto native = IsNative(master);
	const auto address = native
		? QString::fromLatin1(kGramMaster)
		: NormalizeAddress(master);
	const auto key = address;
	auto &state = Lookup(session);
	const auto deliver = [=](QImage image) {
		if (!image.isNull()) {
			image = Images::Circle(image.scaled(
				QSize(size, size) * ratio,
				Qt::IgnoreAspectRatio,
				Qt::SmoothTransformation).convertToFormat(
					QImage::Format_ARGB32_Premultiplied));
			image.setDevicePixelRatio(ratio);
		}
		done(std::move(image));
	};
	if (const auto i = state.images.find(key); i != end(state.images)) {
		deliver(i->second);
		return;
	}
	auto &pending = state.pendingImages[key];
	pending.push_back(deliver);
	if (pending.size() > 1) {
		return;
	}
	const auto weak = base::make_weak(session.get());
	const auto finish = [=](QImage image) {
		const auto strong = weak.get();
		if (!strong) {
			return;
		}
		auto &cache = Lookup(strong);
		if (!image.isNull()) {
			if (cache.images.size() >= 256) {
				cache.images.erase(cache.images.begin());
			}
			cache.images[key] = image;
		}
		auto callbacks = base::take(cache.pendingImages[key]);
		cache.pendingImages.remove(key);
		for (const auto &callback : callbacks) {
			callback(image);
		}
	};
	const auto resource = native
		? u":/gui/art/gram_badge.png"_q
		: address == QString::fromLatin1(kUsdtMaster)
		? u":/gui/art/jetton_usdt.png"_q
		: address == u"EQATcUc69sGSCCMSadsVUKdGwM1BMKS-HKCWGPk60xZGgwsK"_q
		? u":/gui/art/jetton_fish.png"_q
		: QString();
	if (!resource.isEmpty()) {
		finish(Images::Read({ .path = resource, .maxSize = QSize(256, 256) }).image);
		return;
	}
	const auto fetch = [=](QString url, Fn<void()> failed) {
		if (url.startsWith(u"ipfs://"_q)) {
			url = u"https://ipfs.io/ipfs/"_q + url.mid(7);
		}
		if (!url.startsWith(u"https://"_q, Qt::CaseInsensitive)) {
			failed();
			return;
		}
		HttpGet(url, [=](QByteArray bytes) {
			auto image = Images::Read({
				.content = bytes,
				.maxSize = QSize(192, 192),
			}).image;
			if (image.isNull()) {
				failed();
			} else {
				finish(std::move(image));
			}
		}, failed, 5000);
	};
	const auto empty = [=] { finish(QImage()); };
	const auto load = [=](QString url) {
		fetch(url, [=] {
			const auto strong = weak.get();
			if (!strong) {
				return;
			}
			auto &cache = Lookup(strong);
			const auto i = cache.tokens.find(key);
			if (i != end(cache.tokens)
				&& !i->second.meta.imageUrl.isEmpty()
				&& i->second.meta.imageUrl != url) {
				fetch(i->second.meta.imageUrl, empty);
				return;
			}
			if (url.startsWith(u"https://proxy.toncenter.com/"_q)) {
				empty();
				return;
			}
			cache.api.request({
				.post = false,
				.endpoint = u"/api/v3/jetton/masters"_q,
				.query = u"address="_q + Gram::ApiDetails::PercentEncoded(key)
					+ u"&limit=1"_q,
			}, [=](const QByteArray &json) {
				const auto metadata = QJsonDocument::fromJson(json).object()
					.value(u"metadata"_q).toObject();
				for (auto j = metadata.begin(); j != metadata.end(); ++j) {
					if (NormalizeAddress(j.key()) != key) {
						continue;
					}
					const auto info = j.value().toObject().value(
						u"token_info"_q).toArray();
					if (info.isEmpty()) {
						continue;
					}
					const auto thumb = info.first().toObject()
						.value(u"extra"_q).toObject()
						.value(u"_image_medium"_q).toString();
					if (thumb.startsWith(u"https://proxy.toncenter.com/"_q)) {
						fetch(thumb, empty);
						return;
					}
				}
				empty();
			}, [=](const Gram::ApiError &) { empty(); });
		});
	};
	if (const auto i = state.imageUrls.find(key); i != end(state.imageUrls)) {
		load(i->second);
	} else {
		RequestToken(session, address, [=](TokenMeta meta, TokenMarket) {
			load(meta.imageUrl);
		}, empty);
	}
}

QImage LetterAvatar(const QString &symbol, int size) {
	const auto ratio = style::DevicePixelRatio();
	auto result = QImage(
		QSize(size, size) * ratio,
		QImage::Format_ARGB32_Premultiplied);
	result.fill(Qt::transparent);
	auto hash = 0u;
	for (const auto ch : symbol) {
		hash = hash * 31u + ch.unicode();
	}
	const auto letter = symbol.isEmpty()
		? u"?"_q
		: symbol.left(1).toUpper();
	{
		QPainter p(&result);
		p.setRenderHint(QPainter::Antialiasing);
		p.setPen(Qt::NoPen);
		p.setBrush(QColor::fromHsl(int(hash % 360u), 110, 115));
		p.drawEllipse(QRect(QPoint(), result.size()));
		auto font = st::semiboldFont->f;
		font.setPixelSize(std::max(1, int(size * ratio * 0.42)));
		p.setFont(font);
		p.setPen(Qt::white);
		p.drawText(
			QRect(QPoint(), result.size()),
			Qt::AlignCenter,
			letter);
	}
	result.setDevicePixelRatio(ratio);
	return result;
}

namespace {

constexpr auto kVerifiedUrl = "https://api.ston.fi/v1/assets/query"_cs;
constexpr auto kVerifiedRetry = crl::time(60'000);

// Symbol comparison key: case-insensitive, the tether sign reads as T,
// invisible / formatting characters (used by fakes) are dropped.
[[nodiscard]] QString SymbolKey(QString text) {
	while (text.startsWith('$')) {
		text = text.mid(1);
	}
	auto result = QString();
	result.reserve(text.size());
	for (const auto ch : text) {
		if (ch == QChar(0x20AE)) {
			result.append(QChar('T'));
		} else if (ch.isLetterOrNumber()) {
			result.append(ch.toUpper());
		}
	}
	return result;
}

[[nodiscard]] bool LooksLikeAddress(const QString &query) {
	return !NormalizeAddress(query.trimmed()).isEmpty();
}

void LoadVerified(not_null<Main::Session*> session) {
	auto &state = Lookup(session);
	if (state.verifiedLoaded || state.verifiedLoading) {
		return;
	} else if (state.verifiedFailedAt
		&& crl::now() - state.verifiedFailedAt < kVerifiedRetry) {
		// Do not hammer the endpoint, release the waiters with what we have.
		for (const auto &waiter : base::take(state.verifiedWaiters)) {
			waiter();
		}
		return;
	}
	state.verifiedLoading = true;
	const auto weak = base::make_weak(session.get());
	const auto body = QJsonDocument(QJsonObject{
		{ u"condition"_q, u"asset:default_symbol"_q },
		{ u"unconditional_assets"_q, QJsonArray() },
	}).toJson(QJsonDocument::Compact);
	const auto finish = [=](std::optional<base::flat_set<QString>> list) {
		const auto strong = weak.get();
		if (!strong) {
			return;
		}
		auto &state = Lookup(strong);
		state.verifiedLoading = false;
		const auto loaded = list.has_value();
		if (loaded) {
			state.verified = std::move(*list);
			state.verifiedLoaded = true;
		} else {
			state.verifiedFailedAt = crl::now();
		}
		for (const auto &waiter : base::take(state.verifiedWaiters)) {
			waiter();
		}
		if (loaded) {
			state.verifiedReady.fire({});
		}
	};
	HttpPost(kVerifiedUrl.utf16(), body, [=](QByteArray json) {
		const auto assets = QJsonDocument::fromJson(json).object().value(
			u"asset_list"_q).toArray();
		auto result = base::flat_set<QString>();
		for (const auto &value : assets) {
			const auto master = NormalizeAddress(value.toObject().value(
				u"contract_address"_q).toString());
			if (!master.isEmpty()) {
				result.emplace(master);
			}
		}
		if (result.empty()) {
			finish(std::nullopt);
		} else {
			finish(std::move(result));
		}
	}, [=] {
		finish(std::nullopt);
	});
}

// Runs `done` once the verified list is loaded (or failed to load).
void WithVerified(not_null<Main::Session*> session, Fn<void()> done) {
	auto &state = Lookup(session);
	if (state.verifiedLoaded) {
		done();
		return;
	}
	state.verifiedWaiters.push_back(std::move(done));
	LoadVerified(session);
}

void RawSearch(
		not_null<Main::Session*> session,
		const QString &q,
		Fn<void(std::vector<TokenSearchResult>)> done) {
	const auto key = LooksLikeAddress(q) ? q : q.toLower();
	auto &state = Lookup(session);
	if (const auto i = state.searches.find(key)
		; i != end(state.searches)
		&& crl::now() - i->second.second < kTokenCacheTtl) {
		done(i->second.first);
		return;
	}
	auto &waiting = state.pendingSearches[key];
	waiting.push_back(std::move(done));
	if (waiting.size() > 1) {
		return;
	}
	const auto weak = base::make_weak(session.get());
	const auto url = kMarketBase.utf16()
		+ u"/v1/search?q="_q
		+ Gram::ApiDetails::PercentEncoded(q);
	HttpGet(url, [=](QByteArray json) {
		auto list = std::vector<TokenSearchResult>();
		const auto pairs = QJsonDocument::fromJson(json).object().value(
			u"pairs"_q).toArray();
		auto seen = base::flat_set<QString>();
		for (const auto &value : pairs) {
			const auto pair = value.toObject();
			const auto base = pair.value(u"baseToken"_q).toObject();
			const auto master = NormalizeAddress(
				base.value(u"address"_q).toString());
			if (master.isEmpty() || !seen.emplace(master).second) {
				continue;
			}
			auto entry = TokenSearchResult();
			entry.meta = TokenMeta{
				.master = master,
				.symbol = base.value(u"symbol"_q).toString(),
				.name = base.value(u"name"_q).toString(),
				.decimals = 0,
				.imageUrl = pair.value(u"info"_q).toObject().value(
					u"imageUrl"_q).toString(),
			};
			const auto mcap = JsonNumber(pair.value(u"marketCap"_q));
			entry.market = TokenMarket{
				.priceUsd = JsonNumber(pair.value(u"priceUsd"_q)),
				.priceGram = JsonNumber(pair.value(u"priceNative"_q)),
				.change24hPct = JsonNumber(pair.value(
					u"priceChange"_q).toObject().value(u"h24"_q)),
				.mcapUsd = (mcap > 0.)
					? mcap
					: JsonNumber(pair.value(u"fdv"_q)),
			};
			entry.market.valid = (entry.market.priceUsd > 0.);
			list.push_back(std::move(entry));
		}
		if (const auto strong = weak.get()) {
			auto &cache = Lookup(strong);
			for (const auto &entry : list) {
				if (!entry.meta.imageUrl.isEmpty()
					&& !cache.imageUrls.contains(entry.meta.master)) {
					cache.imageUrls[entry.meta.master] = entry.meta.imageUrl;
				}
			}
			cache.searches[key] = { list, crl::now() };
			Deliver(cache.pendingSearches, key, std::move(list));
		}
	}, [=] {
		if (const auto strong = weak.get()) {
			Deliver(Lookup(strong).pendingSearches, key, {});
		}
	});
}

// Exact symbol matches first (gramcore already sorts by liquidity).
void SortBySymbol(std::vector<TokenSearchResult> &list, const QString &q) {
	const auto key = SymbolKey(q);
	std::stable_sort(begin(list), end(list), [&](
			const TokenSearchResult &a,
			const TokenSearchResult &b) {
		const auto ea = (SymbolKey(a.meta.symbol) == key);
		const auto eb = (SymbolKey(b.meta.symbol) == key);
		return ea && !eb;
	});
}

} // namespace

bool IsUsdtTicker(const QString &query) {
	return SymbolKey(query.trimmed()) == u"USDT"_q;
}

bool IsVerified(not_null<Main::Session*> session, const QString &master) {
	if (IsNative(master) || master == QString::fromLatin1(kUsdtMaster)) {
		return true;
	}
	auto &state = Lookup(session);
	if (!state.verifiedLoaded) {
		LoadVerified(session);
		return false;
	}
	return state.verified.contains(NormalizeAddress(master));
}

rpl::producer<> VerifiedListReady(not_null<Main::Session*> session) {
	auto &state = Lookup(session);
	if (state.verifiedLoaded) {
		return rpl::single(rpl::empty);
	}
	LoadVerified(session);
	return state.verifiedReady.events();
}

void PaintVerifiedBadge(QPainter &p, int x, int y, int size) {
	// The rosette of Telegram's verified mark: a 12-point star with
	// rounded joints, the check on top.
	auto hq = PainterHighQualityEnabler(p);
	const auto blue = QColor(0x3E, 0x9B, 0xF0);
	const auto center = QPointF(x + size / 2., y + size / 2.);
	const auto outer = size / 2. - size * 0.03;
	const auto inner = outer * 0.84;
	constexpr auto kPoints = 12;
	constexpr auto kPi = 3.14159265358979323846;
	auto path = QPainterPath();
	for (auto i = 0; i != kPoints * 2; ++i) {
		const auto radius = (i % 2) ? inner : outer;
		const auto angle = kPi * i / kPoints - kPi / 2.;
		const auto point = center + QPointF(
			std::cos(angle) * radius,
			std::sin(angle) * radius);
		if (!i) {
			path.moveTo(point);
		} else {
			path.lineTo(point);
		}
	}
	path.closeSubpath();
	p.setPen(QPen(
		blue,
		size * 0.06,
		Qt::SolidLine,
		Qt::RoundCap,
		Qt::RoundJoin));
	p.setBrush(blue);
	p.drawPath(path);
	auto check = QPainterPath();
	check.moveTo(x + size * 0.30, y + size * 0.52);
	check.lineTo(x + size * 0.44, y + size * 0.65);
	check.lineTo(x + size * 0.71, y + size * 0.37);
	p.setBrush(Qt::NoBrush);
	p.setPen(QPen(
		QColor(Qt::white),
		std::max(1.2, size * 0.11),
		Qt::SolidLine,
		Qt::RoundCap,
		Qt::RoundJoin));
	p.drawPath(check);
}

QString PadDisplayName(const QString &pad) {
	const auto id = pad.trimmed().toLower();
	if (id == u"topblast"_q) {
		return u"TopBlast"_q;
	} else if (id == u"topblast_v2"_q
		|| id == u"topblastv2"_q
		|| id == u"topblast-v2"_q) {
		return u"TopBlast v2"_q;
	} else if (id == u"stonks"_q) {
		return u"Stonks"_q;
	} else if (id == u"uranus"_q) {
		return u"Uranus"_q;
	} else if (id == u"moon"_q) {
		return u"Moon"_q;
	} else if (id == u"blum"_q) {
		return u"Blum"_q;
	} else if (id == u"gaspump"_q) {
		return u"GasPump"_q;
	} else if (id.isEmpty()) {
		return QString();
	}
	return id.left(1).toUpper() + id.mid(1);
}

void SearchTokens(
		not_null<Main::Session*> session,
		const QString &query,
		Fn<void(std::vector<TokenSearchResult>)> done) {
	auto q = query.trimmed();
	while (q.startsWith('$')) {
		q = q.mid(1);
	}
	q = q.left(48);
	if (q.isEmpty()) {
		done({});
		return;
	}
	if (IsUsdtTicker(q)) {
		const auto master = QString::fromLatin1(kUsdtMaster);
		auto item = TokenSearchResult();
		item.meta = TokenMeta{
			.master = master,
			.symbol = u"USDT"_q,
			.name = u"Tether USD"_q,
			.decimals = 6,
		};
		const auto &cache = Lookup(session).tokens;
		if (const auto i = cache.find(master); i != end(cache)) {
			item.market = i->second.market;
		}
		done({ item });
		return;
	}
	// The tether sign does not survive every search index.
	auto upstream = q;
	upstream.replace(QChar(0x20AE), QChar('T'));
	if (LooksLikeAddress(q)) {
		// Any token by its address, verified or not.
		RawSearch(session, upstream, std::move(done));
		return;
	}
	const auto weak = base::make_weak(session.get());
	RawSearch(session, upstream, [=](std::vector<TokenSearchResult> list) {
		const auto strong = weak.get();
		if (!strong) {
			done({});
			return;
		}
		const auto shared = std::make_shared<std::vector<TokenSearchResult>>(
			std::move(list));
		WithVerified(strong, [=] {
			const auto strong = weak.get();
			if (!strong) {
				done({});
				return;
			}
			auto result = std::move(*shared);
			const auto &state = Lookup(strong);
			if (state.verifiedLoaded) {
				result.erase(ranges::remove_if(result, [&](
						const TokenSearchResult &entry) {
					return !state.verified.contains(entry.meta.master);
				}), end(result));
			}
			SortBySymbol(result, q);
			done(std::move(result));
		});
	});
}

void ResolveTicker(
		not_null<Main::Session*> session,
		const QString &ticker,
		Fn<void(QString master)> done) {
	const auto key = SymbolKey(ticker);
	if (key == u"USDT"_q) {
		done(QString::fromLatin1(kUsdtMaster));
		return;
	}
	if (key == u"GRAM"_q || key == u"TON"_q) {
		done(QString::fromLatin1(kGramMaster));
		return;
	}
	if (key.isEmpty()) {
		done(QString());
		return;
	}
	const auto weak = base::make_weak(session.get());
	RawSearch(session, key, [=](std::vector<TokenSearchResult> list) {
		const auto strong = weak.get();
		if (!strong) {
			done(QString());
			return;
		}
		WithVerified(strong, [=] {
			const auto strong = weak.get();
			if (!strong) {
				done(QString());
				return;
			}
			const auto &state = Lookup(strong);
			// A verified token with this exact symbol wins, then the most
			// liquid exact match (fresh memes are never verified).
			auto fallback = QString();
			for (const auto &entry : list) {
				if (SymbolKey(entry.meta.symbol) != key) {
					continue;
				}
				if (state.verified.contains(entry.meta.master)) {
					done(entry.meta.master);
					return;
				} else if (fallback.isEmpty()) {
					fallback = entry.meta.master;
				}
			}
			done(fallback);
		});
	});
}

// Token actions share the wallet's v3 transport and account lifetime.
void RequestActivity(
		not_null<Main::Session*> session,
		Fn<void(std::vector<Activity>)> done,
		bool fresh) {
	const auto account = session->wallet().addressFriendly(true);
	if (account.isEmpty()) {
		return;
	}
	const auto weak = base::make_weak(session.get());
	auto &state = Lookup(session);
	if (!fresh && state.activityAccount == account && crl::now() - state.activityAt < 1400) {
		done(state.activity);
		return;
	}
	auto &waiting = state.pendingActivity[account];
	waiting.push_back(std::move(done));
	if (waiting.size() > 1) {
		return;
	}
	const auto abandon = [=] {
		if (const auto strong = weak.get()) {
			Lookup(strong).pendingActivity.remove(account);
		}
	};
	state.api.request({
		.post = false,
		.endpoint = u"/api/v3/actions"_q,
		.query = u"account="_q + Gram::ApiDetails::PercentEncoded(account)
			+ u"&action_type=jetton_swap&action_type=jetton_transfer&limit=80&sort=desc"_q,
	}, [=](const QByteArray &json) {
		const auto strong = weak.get();
		if (!strong || strong->wallet().addressFriendly(true) != account) {
			abandon();
			return;
		}
		const auto root = QJsonDocument::fromJson(json).object();
		const auto entries = root.value(u"actions"_q);
		if (!entries.isArray()) {
			abandon();
			return;
		}
		const auto metadata = root.value(u"metadata"_q).toObject();
		const auto asset = [&](QJsonObject leg, bool native) {
			auto part = ActivityAmount();
			const auto raw = leg.value(u"asset"_q);
			const auto key = raw.toString();
			part.master = (native && raw.isNull())
				? QString::fromLatin1(kGramMaster)
				: NormalizeAddress(key);
			if (part.master.isEmpty()) {
				return part;
			}
			auto decimals = -1;
			if (IsNative(part.master)) {
				part.symbol = u"GRAM"_q;
				decimals = 9;
			} else if (part.master == QString::fromLatin1(kUsdtMaster)) {
				part.symbol = u"USDT"_q;
				decimals = 6;
			} else {
				const auto info = metadata.value(key).toObject()
					.value(u"token_info"_q).toArray();
				if (!info.isEmpty()) {
					const auto data = info.first().toObject();
					const auto value = data.value(u"extra"_q).toObject()
						.value(u"decimals"_q);
					auto ok = false;
					decimals = value.toVariant().toInt(&ok);
					if (!ok) {
						decimals = -1;
					}
					part.symbol = data.value(u"symbol"_q).toString().left(12);
					part.symbol.remove(QRegularExpression(u"[^A-Za-z0-9._-]"_q));
				}
				if (part.symbol.isEmpty() || IsUsdtTicker(part.symbol)
					|| part.symbol.toUpper() == u"GRAM"_q) {
					part.symbol = part.master.left(7);
				}
			}
			auto units = leg.value(u"amount"_q).toString();
			if (units.isEmpty() || units.size() > 40
				|| units.contains(QRegularExpression(u"[^0-9]"_q))) {
				return part;
			}
			if (decimals < 0 || decimals > 30) {
				part.amount = units + u" raw"_q;
				part.shortAmount = part.amount;
			} else {
				part.shortAmount = FormatTokenAmount(UnitsToAmount(units, decimals));
				if (decimals) {
					units = units.rightJustified(decimals + 1, QChar('0'));
					units.insert(units.size() - decimals, QChar('.'));
					while (units.endsWith(QChar('0'))) {
						units.chop(1);
					}
					if (units.endsWith(QChar('.'))) {
						units.chop(1);
					}
				}
				part.amount = units;
			}
			return part;
		};
		auto list = std::vector<Activity>();
		auto seen = base::flat_set<QString>();
		for (const auto &entry : entries.toArray()) {
			const auto obj = entry.toObject();
			const auto details = obj.value(u"details"_q).toObject();
			const auto type = obj.value(u"type"_q).toString();
			auto row = Activity();
			row.id = obj.value(u"action_id"_q).toString();
			row.finalized = obj.value(u"finality"_q).toString() == u"finalized"_q;
			row.date = obj.value(u"end_utime"_q).toInt();
			row.trace = QByteArray::fromBase64(obj.value(u"trace_id"_q).toString().toLatin1());
			if (!obj.value(u"success"_q).toBool() || row.id.isEmpty()
				|| !row.date || seen.contains(row.id)) {
				continue;
			}
			const auto sender = NormalizeAddress(details.value(u"sender"_q).toString());
			if (type == u"jetton_swap"_q && sender == account) {
				const auto input = details.value(u"dex_incoming_transfer"_q).toObject();
				const auto output = details.value(u"dex_outgoing_transfer"_q).toObject();
				row.first = asset(input, true);
				row.second = asset(output, true);
				row.peer = NormalizeAddress(output.value(u"destination"_q).toString());
				if (row.second.amount.isEmpty() || row.peer != account) {
					continue;
				}
			} else if (type == u"jetton_transfer"_q) {
				const auto receiver = NormalizeAddress(details.value(u"receiver"_q).toString());
				if (sender != account && receiver != account) {
					continue;
				}
				row.queryId = details.value(u"query_id"_q).toString();
				row.rawUnits = details.value(u"amount"_q).toString();
				row.incoming = receiver == account;
				row.peer = row.incoming ? sender : receiver;
				row.first = asset(details, false);
			} else {
				continue;
			}
			if (!row.first.amount.isEmpty() && !row.peer.isEmpty()) {
				seen.emplace(row.id);
				list.push_back(std::move(row));
			}
		}
		auto &cache = Lookup(strong);
		cache.activityAccount = account;
		cache.activityAt = crl::now();
		cache.activity = list;
		Deliver(cache.pendingActivity, account, std::move(list));
	}, [=](const Gram::ApiError &) { abandon(); });
}

void RequestBalances(
		not_null<Main::Session*> session,
		Fn<void(std::vector<TokenBalance>)> done,
		bool needPrices,
		bool usdtOnly) {
	const auto owner = session->wallet().address();
	if (!owner || owner->isEmpty()) {
		done({});
		return;
	}
	auto &state = Lookup(session);
	const auto key = *owner + (usdtOnly
		? u":usdt"_q
		: needPrices ? u":usd"_q : u":raw"_q);
	auto &waiting = state.pendingBalances[key];
	waiting.push_back(std::move(done));
	if (waiting.size() > 1) {
		return;
	}
	const auto weak = base::make_weak(session.get());
	const auto complete = [=](std::vector<TokenBalance> list) {
		if (const auto strong = weak.get()) {
			if (strong->wallet().address() != owner) {
				list.clear();
			}
			Deliver(Lookup(strong).pendingBalances, key, std::move(list));
		}
	};
	state.api.request({
		.post = false,
		.endpoint = u"/api/v3/jetton/wallets"_q,
		.query = u"owner_address="_q
			+ Gram::ApiDetails::PercentEncoded(*owner)
			+ u"&exclude_zero_balance=true&limit=100&offset=0"_q,
	}, [=](const QByteArray &json) {
		const auto strong = weak.get();
		if (!strong) {
			return;
		}
		const auto root = QJsonDocument::fromJson(json).object();
		const auto wallets = root.value(u"jetton_wallets"_q).toArray();
		const auto metadata = root.value(u"metadata"_q).toObject();
		struct Collect {
			std::vector<TokenBalance> list;
			int waiting = 0;
			Fn<void(std::vector<TokenBalance>)> done;
		};
		const auto collect = std::make_shared<Collect>();
		collect->done = complete;
		for (const auto &entry : wallets) {
			const auto object = entry.toObject();
			const auto master = NormalizeAddress(
				object.value(u"jetton"_q).toString());
			if (usdtOnly && master != QString::fromLatin1(kUsdtMaster)) {
				continue;
			}
			const auto units = object.value(u"balance"_q).toString();
			if (master.isEmpty() || units.isEmpty() || units == u"0"_q) {
				continue;
			}
			auto balance = TokenBalance{
				.meta = TokenMeta{ .master = master },
				.ownerAddress = NormalizeAddress(*owner),
				.walletAddress = NormalizeAddress(
					object.value(u"address"_q).toString()),
				.balanceUnits = units,
			};
			if (usdtOnly) {
				balance.meta.symbol = u"USDT"_q;
				balance.meta.decimals = 6;
				complete({ std::move(balance) });
				return;
			}
			// toncenter's own metadata, used until the market answers.
			const auto raw = object.value(u"jetton"_q).toString();
			const auto info = metadata.value(raw).toObject()
				.value(u"token_info"_q).toArray();
			if (!info.isEmpty()) {
				const auto first = info.first().toObject();
				balance.meta.symbol = first.value(u"symbol"_q).toString();
				balance.meta.name = first.value(u"name"_q).toString();
				balance.meta.imageUrl = first.value(u"image"_q).toString();
				const auto extra = first.value(u"extra"_q).toObject();
				const auto thumb = extra.value(u"_image_medium"_q).toString();
				if (thumb.startsWith(u"https://proxy.toncenter.com/"_q)) {
					balance.meta.imageUrl = thumb;
				}
				if (!balance.meta.imageUrl.isEmpty()) {
					Lookup(strong).imageUrls[master] = balance.meta.imageUrl;
				}
				const auto decimals = extra.value(u"decimals"_q);
				balance.meta.decimals = decimals.isString()
					? decimals.toString().toInt()
					: decimals.isDouble()
					? decimals.toInt()
					: 9;
			}
			if (master == QString::fromLatin1(kUsdtMaster)) {
				balance.meta.symbol = u"USDT"_q;
				balance.meta.decimals = 6;
			}
			if (collect->list.size() < 12
				&& Lookup(strong).imageUrls.contains(master)) {
				RequestTokenImage(strong, master, 48, [](QImage) {});
			}
			collect->list.push_back(std::move(balance));
		}
		const auto finish = [=] {
			auto list = std::move(collect->list);
			const auto value = [](const TokenBalance &balance) {
				return UnitsToAmount(
					balance.balanceUnits,
					balance.meta.decimals) * balance.market.priceUsd;
			};
			ranges::sort(list, [&](const auto &a, const auto &b) {
				return value(a) > value(b);
			});
			collect->done(std::move(list));
		};
		collect->waiting = int(collect->list.size());
		if (!collect->waiting || (!needPrices && ranges::all_of(
				collect->list,
				[](const TokenBalance &entry) {
					return !entry.meta.symbol.isEmpty();
				}))) {
			finish();
			return;
		}
		for (auto i = 0, count = collect->waiting; i != count; ++i) {
			const auto master = collect->list[i].meta.master;
			const auto apply = [=](
					std::optional<TokenMeta> meta,
					TokenMarket market) {
				auto &balance = collect->list[i];
				if (meta) {
					const auto hasMetadata = !balance.meta.symbol.isEmpty();
					if (!meta->symbol.isEmpty()) {
						balance.meta.symbol = meta->symbol;
					}
					if (!meta->name.isEmpty()) {
						balance.meta.name = meta->name;
					}
					if (!meta->imageUrl.isEmpty()) {
						balance.meta.imageUrl = meta->imageUrl;
					}
					if (!hasMetadata) {
						balance.meta.decimals = meta->decimals;
					}
				}
				if (balance.meta.master == QString::fromLatin1(kUsdtMaster)) {
					balance.meta.symbol = u"USDT"_q;
					balance.meta.decimals = 6;
				}
				balance.market = market;
				if (!--collect->waiting) {
					finish();
				}
			};
			if (!needPrices && !collect->list[i].meta.symbol.isEmpty()) {
				apply(std::nullopt, TokenMarket());
				continue;
			}
			RequestToken(strong, master, [=](TokenMeta meta, TokenMarket m) {
				apply(meta, m);
			}, [=] {
				apply(std::nullopt, TokenMarket());
			});
		}
	}, [=](const Gram::ApiError &) {
		complete({});
	});
}

double UnitsToAmount(const QString &units, int decimals) {
	auto ok = false;
	const auto value = units.toDouble(&ok);
	return ok ? (value / std::pow(10., decimals)) : 0.;
}

QString FormatTokenAmount(double value) {
	const auto locale = QLocale();
	if (value >= 1'000'000'000.) {
		return locale.toString(value / 1'000'000'000., 'f', 2) + u"B"_q;
	} else if (value >= 1'000'000.) {
		return locale.toString(value / 1'000'000., 'f', 2) + u"M"_q;
	} else if (value >= 1000.) {
		return locale.toString(value, 'f', 0);
	} else if (value >= 1.) {
		return locale.toString(value, 'f', 2);
	} else if (value <= 0.) {
		return u"0"_q;
	}
	return locale.toString(value, 'g', 3);
}

QString FormatUsd(double value) {
	const auto locale = QLocale();
	if (value >= 1'000'000'000.) {
		return u"$"_q + locale.toString(value / 1e9, 'f', 2) + u"B"_q;
	} else if (value >= 1'000'000.) {
		return u"$"_q + locale.toString(value / 1e6, 'f', 2) + u"M"_q;
	} else if (value >= 10'000.) {
		return u"$"_q + locale.toString(value / 1e3, 'f', 1) + u"K"_q;
	}
	return u"$"_q + locale.toString(value, 'f', 2);
}

QString FormatPrice(double usd) {
	if (usd <= 0.) {
		return u"—"_q;
	} else if (usd >= 1.) {
		return u"$"_q + QLocale().toString(usd, 'f', 2);
	}
	// $0.0₄344 style for tiny prices, like the wallet amounts elsewhere.
	const auto zeros = int(std::floor(-std::log10(usd)));
	const auto digits = int(std::round(usd * std::pow(10., zeros + 3)));
	auto significant = QString::number(digits);
	while (significant.size() > 1 && significant.endsWith(u'0')) {
		significant.chop(1);
	}
	if (zeros >= 4) {
		static const auto sub = std::array<QChar, 10>{ {
			QChar(0x2080), QChar(0x2081), QChar(0x2082), QChar(0x2083),
			QChar(0x2084), QChar(0x2085), QChar(0x2086), QChar(0x2087),
			QChar(0x2088), QChar(0x2089),
		} };
		auto count = QString();
		for (const auto ch : QString::number(zeros)) {
			count.append(sub[ch.digitValue()]);
		}
		return u"$0.0"_q + count + significant;
	}
	return u"$0."_q + QString(zeros, u'0') + significant;
}

QString FormatChange(double pct) {
	const auto sign = (pct > 0.) ? u"+"_q : (pct < 0.) ? u"−"_q : QString();
	return sign + QLocale().toString(std::abs(pct), 'f', 2) + u'%';
}

QString Localized(const QString &english, const char *russian) {
	const auto id = Lang::GetInstance().id();
	return (id == u"ru"_q || id.startsWith(u"ru-"_q))
		? QString::fromUtf8(russian)
		: english;
}

} // namespace Wallet::Tokens
