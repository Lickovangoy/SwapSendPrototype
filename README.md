# Swap & Send for Telegram Desktop

Swap GRAM for USDT, open a conversation and send the USDT through **Money** in the chat attachment menu. An animated receipt appears in the conversation once the transfer is confirmed.

This independent C++ and Qt prototype extends [Telegram Desktop](https://github.com/telegramdesktop/tdesktop). The Windows x64 demo uses the desktop client’s wallet, chat and animation code. The receipt is rendered locally by this fork. It does not create a new Telegram message type or require a modified Telegram server.

## Walk through the demo

> **Live funds.** For a read-only walkthrough, stop before pressing **Swap** or **Send**. Both buttons can submit real transactions without another confirmation. Wallet unlock may still be required.

1. Open **Money → Swap**. Set GRAM as the input and search for USDT as the output.
2. Enter an amount. Review the quote, route and slippage. **Swapped** indicates submission. Wait for USDT to appear under **Tokens**.
3. Open a chat with a contact who has a wallet address. Open the paperclip menu and choose **Money**.
4. Check the recipient, click **GRAM** next to the amount and select **USDT**. Enter an amount or click the balance to use the available USDT.
5. After confirmation, the chat shows the signed amount, recipient, wallet address and animated USDT gem. The receipt uses the same layout as a GRAM transfer.

## Implementation notes

The client pins the USDT contract and matches finalized transfers by token, recipient, amount and query ID. The wallet also checks the action ID to avoid duplicate receipts when the history refresh and send confirmation arrive together.

| Feature | Source |
| --- | --- |
| Swap interface and routing | [Swap](Telegram/SourceFiles/wallet/wallet_swap.cpp) · [Routes](Telegram/SourceFiles/wallet/wallet_swap_routes.cpp) |
| Token balances and activity | [Tokens](Telegram/SourceFiles/wallet/wallet_jettons.cpp) · [Market](Telegram/SourceFiles/wallet/wallet_market.cpp) |
| Recipient, asset picker and send confirmation | [Wallet content](Telegram/SourceFiles/wallet/wallet_content.cpp) · [Payloads](Telegram/SourceFiles/wallet/wallet_swap_payloads.cpp) |
| Chat receipt and animation | [Transfer card](Telegram/SourceFiles/history/view/media/history_view_gram_transfer.cpp) · [Gradient](Telegram/SourceFiles/wallet/wallet_card_gradient.cpp) · [USDT gem](Telegram/Resources/art/usdt-gem.tgs) |

**Known issue.** In the recorded Windows build, the gem animates but the sent ribbon can appear immediately, skipping the clock and sparkle burst.

## Build on Windows x64

Follow the [Windows prerequisites](docs/building-win.md) and obtain your own [Telegram API credentials](docs/api_credentials.md). In the configured Visual Studio terminal, run the following from your build directory. Replace both placeholders with local values.

```bat
git clone --recursive https://github.com/Lickovangoy/SwapSendPrototype.git tdesktop
tdesktop\Telegram\build\prepare\win.bat
cd tdesktop\Telegram
configure.bat x64 -D TDESKTOP_API_ID=YOUR_API_ID -D TDESKTOP_API_HASH=YOUR_API_HASH
```

Open `tdesktop\out\Telegram.slnx` from the build directory and build the **Telegram** target. Use a recursive clone to fetch the pinned submodules. The GitHub source ZIP omits them.

## Offline checks

Run `bash scripts/check-payloads.sh` from the repository root with a C++20 compiler. These standalone tests check jetton transfer fields and Teledex message hashes without login, network access, signing or a funded wallet.

[License](LICENSE) · [Telegram Desktop notices](LEGAL)
