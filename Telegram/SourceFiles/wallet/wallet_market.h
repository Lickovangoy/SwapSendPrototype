/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

// Gram fork: market data for jettons. The public contract lives in
// wallet_tokens_api.h, this header only adds helpers shared by the
// jettons tab and the token box.

#include <QtCore/QByteArray>
#include "wallet/wallet_tokens_api.h"

namespace Wallet::Tokens {

inline constexpr auto kUsdtMaster =
	"EQCxE6mUtQJKFnGfaROTKOt1lZbDiiX1kCixRv7Nw2Id_sDs";
[[nodiscard]] bool IsUsdtTicker(const QString &query);

[[nodiscard]] bool IsNative(const QString &master);

struct ActivityAmount {
	QString master;
	QString symbol;
	QString amount;
	QString shortAmount;
	friend bool operator==(const ActivityAmount &, const ActivityAmount &) = default;
};

struct Activity {
	QString queryId;
	QString rawUnits;
	QString id;
	QByteArray trace;
	int date = 0;
	bool finalized = false;
	bool incoming = false;
	QString peer;
	ActivityAmount first;
	ActivityAmount second;
	friend bool operator==(const Activity &, const Activity &) = default;
};

void RequestActivity(
		not_null<Main::Session*> session,
		Fn<void(std::vector<Activity>)> done,
	bool fresh = false);

// "1 234.56", "0.000034", "12.4K" style amounts for rows.
[[nodiscard]] QString FormatTokenAmount(double value);
[[nodiscard]] QString FormatUsd(double value);
[[nodiscard]] QString FormatPrice(double usd);
[[nodiscard]] QString FormatChange(double pct);

// Raw integer units -> human amount by decimals.
[[nodiscard]] double UnitsToAmount(const QString &units, int decimals);

// Russian text when the interface language is Russian, the English
// lang.strings phrase otherwise (custom keys have no cloud translation).
[[nodiscard]] QString Localized(const QString &english, const char *russian);

} // namespace Wallet::Tokens
