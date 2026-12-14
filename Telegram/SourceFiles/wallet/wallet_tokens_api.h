/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

// Gram fork: shared contract between the jettons tab / market data
// (wallet_market.*), the swap flow (wallet_swap*.*) and the in-chat
// CA / cashtag token card (history token card). Each side implements only
// its own functions; nobody edits this header without updating all users.

#include "base/basic_types.h"

#include <QtCore/QString>
#include <QtGui/QImage>
#include <rpl/producer.h>

class QPainter;

#include <vector>

namespace Main {
class Session;
} // namespace Main

namespace Window {
class SessionController;
} // namespace Window

namespace Wallet::Tokens {

// The native coin is addressed by this pseudo master everywhere.
inline constexpr auto kGramMaster = "native";

struct TokenMeta {
	QString master;   // jetton master, user-friendly bounceable (EQ...)
	QString symbol;
	QString name;
	int decimals = 9;
	QString imageUrl;
};

struct TokenMarket {
	double priceUsd = 0.;
	double priceGram = 0.;
	double change24hPct = 0.; // +12.4 means +12.4%
	double mcapUsd = 0.;
	int holders = 0;
	bool valid = false;

	// Launchpad bonding curve (gramcore is_bonding / bonding_*), the token
	// trades on the curve until it migrates to a DEX.
	bool bonding = false;
	double bondingProgress = 0.;   // 0..100
	double bondingCollected = 0.;  // GRAM
	double bondingTarget = 0.;     // GRAM
	QString pad;                   // gramcore "dex": topblast, stonks, ...
};

struct TokenBalance {
	TokenMeta meta;
	TokenMarket market;
	QString ownerAddress;
	QString walletAddress; // owner's jetton wallet
	QString balanceUnits;  // raw integer units as decimal string
};

enum class ChartRange {
	Day,
	Week,
	Month,
};

struct ChartPoint {
	int64 time = 0;   // unix seconds
	double usd = 0.;
};

// ---- wallet_market.cpp (jettons / market agent) ----

// Metadata + market snapshot of one token. `done` on the main thread,
// cached for a short time; `fail` when the address is not a jetton.
void RequestToken(
	not_null<Main::Session*> session,
	const QString &master,
	Fn<void(TokenMeta, TokenMarket)> done,
	Fn<void()> fail = nullptr);

void RequestChart(
	not_null<Main::Session*> session,
	const QString &master,
	ChartRange range,
	Fn<void(std::vector<ChartPoint>)> done);

// Round token picture (native coin -> official GRAM logo), size in px.
void RequestTokenImage(
	not_null<Main::Session*> session,
	const QString &master,
	int size,
	Fn<void(QImage)> done);

// Balances of the signed-in wallet, non-zero jettons only.
void RequestBalances(
	not_null<Main::Session*> session,
	Fn<void(std::vector<TokenBalance>)> done,
	bool needPrices = true,
	bool usdtOnly = false);

// Search over all TON jettons with pools (gramcore): ticker with or
// without '$', part of the name, or an address. Exact ticker first,
// then by liquidity. Results also warm the RequestToken() cache key
// for the image url. `done` on the main thread, empty on failure.
struct TokenSearchResult {
	TokenMeta meta;      // decimals are unknown here (0), ask RequestToken
	TokenMarket market;
};
void SearchTokens(
	not_null<Main::Session*> session,
	const QString &query,
	Fn<void(std::vector<TokenSearchResult>)> done);

// Best match for a cashtag ($UTYA / $utya / UTYA), empty if none.
void ResolveTicker(
	not_null<Main::Session*> session,
	const QString &ticker,
	Fn<void(QString master)> done);

// Verified tokens: the STON.fi default-symbol list (fetched once per
// session and cached). GRAM is always verified. Until the list arrives
// IsVerified() is false; VerifiedListReady() fires when it is loaded.
[[nodiscard]] bool IsVerified(
	not_null<Main::Session*> session,
	const QString &master);
[[nodiscard]] rpl::producer<> VerifiedListReady(
	not_null<Main::Session*> session);

// Telegram-style blue verified badge (rosette with a check), size px.
void PaintVerifiedBadge(QPainter &p, int x, int y, int size);

// "TopBlast", "Stonks", "Moon", "Blum", ... for a gramcore pad id.
[[nodiscard]] QString PadDisplayName(const QString &pad);

// Round placeholder with the first letter, for tokens without a picture.
[[nodiscard]] QImage LetterAvatar(const QString &symbol, int size);

// Normalizes any raw / user-friendly address text to the EQ... form,
// empty if it is not an address.
[[nodiscard]] QString NormalizeAddress(const QString &text);

// ---- wallet_swap.cpp (swap agent) ----

// Opens the wallet on the swap screen with the pair preset.
// Use kGramMaster for the native coin.
void OpenSwap(
	not_null<Window::SessionController*> controller,
	const QString &payMaster,
	const QString &getMaster);

} // namespace Wallet::Tokens
