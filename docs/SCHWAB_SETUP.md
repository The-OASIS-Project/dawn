# Charles Schwab Setup (Stocks Tool)

DAWN's **stocks** tool provides live stock quotes and read-only access to your
Charles Schwab portfolio (holdings + balances across all your linked accounts).
This is **read-only** — it never places trades.

Enrollment is a one-time (per-week) command-line step because Schwab pins its
OAuth redirect to a URL registered in your developer app; it does not use DAWN's
WebUI callback.

---

## 1. Create / reuse a Schwab developer app

1. Sign in at <https://developer.schwab.com> and create an app (or reuse an
   existing one, e.g. from a prior project).
2. Add both API products the tool needs: **Accounts and Trading** and
   **Market Data**. The app must reach **"Ready For Use"** status.
3. Register a **Callback URL**. Schwab requires it to be **HTTPS on a loopback
   host with a port above 1024**, matched exactly — for example:

   ```
   https://127.0.0.1:8000/callback
   ```

4. Note the app's **App Key** (client id) and **Secret** (client secret).

Nothing listens on that callback URL — during linking you copy the URL Schwab
redirects you to out of the browser's address bar. (If you happen to have another
app — e.g. a `reactor-trading` server — actually listening on that port, it will
receive the redirect. It's plain HTTP so the browser's TLS attempt fails, but the
authorization code is still in the address bar; stop that server or register a
different port to avoid confusion.)

## 2. Configure the credentials

Add the app credentials to `secrets.toml` (never commit this file):

```toml
[secrets.schwab]
client_id = "your-schwab-app-key"
client_secret = "your-schwab-app-secret"
redirect_url = "https://127.0.0.1:8000/callback"   # must EXACTLY match the app registration
```

`redirect_url` defaults to `https://127.0.0.1:8000/callback` if omitted. You can
also set these in the WebUI **Settings → Secrets** panel, or via the
`DAWN_SCHWAB_CLIENT_ID` / `DAWN_SCHWAB_CLIENT_SECRET` / `DAWN_SCHWAB_REDIRECT_URL`
environment variables.

Restart the daemon (or save settings) so it picks up the credentials. Until the
credentials are set, the stocks tool stays hidden from the assistant.

## 3. Link your Schwab account

On the DAWN host, run:

```bash
dawn-admin schwab auth
```

This prints an authorization URL. Open it in a browser, sign in, and approve
access. Schwab redirects you to your callback URL (the page may show a
"can't connect" error — that's expected). **Copy the full URL from the address
bar** and paste it back at the prompt. You have about 5 minutes.

On success DAWN stores the tokens encrypted and auto-refreshes them from then on.

- Multi-user installs: `dawn-admin schwab auth --user <id>` (default is user 1).
- Check status any time: `dawn-admin schwab status` shows the link state and how
  many days remain before you must re-link.

## 4. Weekly re-link

Schwab's refresh token has a **fixed 7-day lifetime** and cannot be extended.
About once a week you must re-run `dawn-admin schwab auth`. When the link lapses,
a stocks request returns a clear "re-link" message instead of data, and
`dawn-admin schwab status` counts down the days.

## 5. Using it

Ask the assistant naturally, for example:

- "What's NVDA trading at?" / "Quote AAPL, AMD, and ARM."
- "Show me my portfolio." / "What are my Schwab balances?"
- "How has TSM done over the past year?" (price history + return/volatility/drawdown)
- "How did NVDA do between March and June?" (history over an explicit date range)
- "Chart NVDA's last 3 months." (history → an inline chart)
- "What's AAPL's P/E and dividend yield?" (fundamentals)
- "Show my recent transactions." / "What dividends did I get this month?" (transactions)
- "List my deposits and withdrawals since July." (transactions over a date range)
- "Chart my portfolio's value this year." (portfolio_history → an inline chart)

Notes:

- **Quotes may be delayed** if your Schwab app's market-data entitlement is for
  delayed data — such quotes are labeled `[delayed]`.
- **Account numbers are masked** to the last four digits everywhere they appear.
- **Transactions cover a recent window only** — Schwab serves roughly the last year of
  activity, so this is recent trades/dividends/transfers, not lifetime history.
- The tool is read-only. Trading is a separate, future capability.

## 6. Portfolio value history

Schwab's API returns only current account values, never past ones, so DAWN records
them itself: once each US trading day after the close it stores every linked
user's account values, cash, holdings, and the deposits and withdrawals made since
the previous snapshot. The
`portfolio_history` action reads them back (the `history` action stays the price
history of one symbol).

- **When:** from `snapshot_time` (default 16:30 US/Eastern) on NYSE trading days,
  checked every 15 minutes by the daemon's maintenance thread, so the recording
  lands between 16:30 and 16:45. Weekends and NYSE holidays are skipped. DAWN must
  be running then: there is no backfill, because Schwab has no past values to
  backfill from.
- **What the assistant gets:** the total value per recorded day as a chartable
  series (up to 60 points), the change over the window (with the deposits and
  withdrawals made in it named, since a change that includes them is not a
  return), and the days that are missing (up to 20 of each kind named, the rest
  counted), in two kinds:
  - **Skipped**: the recording ran but failed, with why (most often the weekly
    re-link lapsed). Nothing is recorded for that day; DAWN tries again hourly
    until midnight US/Eastern, and a success replaces the skip. The first failure
    of a day also shows a banner in the WebUI, or, when no WebUI tab is open, a
    notification shown the next time you connect.
  - **Not recorded**: a trading day with no record at all (DAWN wasn't running
    after the close, or recording was off).
- **Where:** `auth.db`, in `stocks_snapshots` (one row per account per date:
  `total_value`, `cash`, and `deposits`/`withdrawals` since the account's previous
  snapshot, so each flow sits between the two values it moved; NULL when Schwab's
  transactions couldn't be read), `stocks_snapshot_holdings`
  (`symbol`, `quantity`, `price`, `market_value`, `cost_basis` per holding) and
  `stocks_snapshot_skips` (`snap_date`, `reason`). Dates are the US/Eastern trading
  date; accounts are the masked `…1234` label. A user's rows are deleted with the
  user.
- **Settings** (`dawn.toml`):

  ```toml
  [stocks]
  snapshot_enabled = true     # record the daily snapshot
  snapshot_time = "16:30"     # US/Eastern; times before the 16:00 close are raised to 16:00
  ```

## Troubleshooting

| Symptom | Cause / fix |
|---|---|
| Tool never appears to the assistant | `client_id`/`client_secret` not set in `[secrets.schwab]`, or daemon not restarted. |
| "Your Schwab account isn't linked yet" | Run `dawn-admin schwab auth`. |
| "Your Schwab link expired" | The 7-day refresh token lapsed — re-run `dawn-admin schwab auth`. |
| Portfolio history lists a day as skipped | That day's recording failed for the reason shown, most often a lapsed link. Re-link before midnight US/Eastern and the hourly retry records the day; after that the day stays a gap. |
| Portfolio history lists days as not recorded | DAWN wasn't running between the close and midnight US/Eastern those days, or `[stocks] snapshot_enabled` was off. |
| Enrollment fails after pasting the URL | The paste may have taken >5 min, or the app key/secret/redirect don't match. Re-run and paste promptly; verify the callback URL matches the app registration exactly. |
| "URL origin/path does not match the configured redirect" | The pasted URL's scheme/host/port/path must equal `redirect_url`. |
