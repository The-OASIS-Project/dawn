# YouTube Setup (YouTube Tool)

DAWN's **youtube** tool reads analytics for **your own channel** and public data
about **any channel**. It is **read-only**: it asks Google for read-only scopes
and has no action that uploads, edits, deletes or manages anything.

Two independent parts, set up either or both:

| Part | What it gives | Needs |
|---|---|---|
| **Your channel** | overview, uploads, per-video analytics, first-7/30-day comparison, audience, media kit, impressions/CTR | Google OAuth client + `dawn-admin youtube auth` |
| **Public lookups** | any channel's subscribers, recent videos and view counts; comments | a YouTube Data API key (or, except for comments, the linked channel's token) |

---

## 1. Google Cloud project and APIs

Use the same Google Cloud project as DAWN's Calendar/Email if you already have
one ([GOOGLE_OAUTH_SETUP.md](GOOGLE_OAUTH_SETUP.md)), or create one at
<https://console.cloud.google.com>.

In **APIs & Services > Library**, enable:

- **YouTube Data API v3**: channel, video and comment data
- **YouTube Analytics API**: views, watch time, retention, traffic, audience, revenue
- **YouTube Reporting API**: thumbnail impressions, impressions CTR and end-screen
  stats (see [Impressions and click-through rate](#impressions-and-click-through-rate))

## 2. OAuth client (your channel)

If Calendar/Email already use Google OAuth, the existing **Web application** client
and its redirect URI work as they are: skip to step 3.

Otherwise follow [GOOGLE_OAUTH_SETUP.md](GOOGLE_OAUTH_SETUP.md) steps 3-5 (consent
screen, Web application client, redirect URI, `[secrets.google]` in
`secrets.toml`). On the consent screen, add these scopes:

- `https://www.googleapis.com/auth/youtube.readonly`
- `https://www.googleapis.com/auth/yt-analytics.readonly`
- `https://www.googleapis.com/auth/yt-analytics-monetary.readonly` (revenue, RPM, CPM)

**Publishing status matters.** While the consent screen is in **Testing**, Google
expires refresh tokens after **7 days**, and you would have to re-link weekly. Set
it to **In production** (APIs & Services > OAuth consent screen > Publish app).
You do not need Google's verification for your own use; the sign-in page shows an
"unverified app" warning that you click through (Advanced > Go to ...).

## 3. Link your channel

Restart DAWN after editing `secrets.toml`, then:

```bash
dawn-admin youtube auth --user 1
```

1. Open the printed URL, sign in, and **pick the channel** (a channel on a Brand
   Account appears as its own choice). Leave every permission ticked; untick the
   revenue one only if you don't want DAWN to see revenue.
2. Google redirects to DAWN's `/oauth/callback`. The page may say "Authorization
   successful" or fail to load; either way copy the **full URL** from the address
   bar and paste it at the prompt within 5 minutes.

```bash
dawn-admin youtube status --user 1
```

shows whether a channel is linked and what the grant can read. The token is
stored encrypted under its own entry, apart from any Calendar/Email grant for the
same Google account, and refreshes automatically. To switch channels, run
`youtube auth` again. To unlink, run `dawn-admin youtube unlink --user 1`: it
deletes DAWN's tokens and leaves Google's side alone. Removing DAWN under
<https://myaccount.google.com/permissions> revokes at Google, and also ends any
Calendar or Email link DAWN has to that same Google account. The reverse holds
too, so while a channel is linked, removing a Calendar or Email account in the
WebUI deletes DAWN's token without revoking it at Google.

`--user` defaults to 1. One channel per DAWN user.

## 4. API key (public lookups)

In **APIs & Services > Credentials > Create credentials > API key**. Restrict it:
**API restrictions > YouTube Data API v3** only. Then in `secrets.toml`, under
`[secrets]`, or the WebUI's Settings > API Keys:

```toml
[secrets]
youtube_api_key = "AIza..."
```

or the environment: `YOUTUBE_API_KEY=AIza...`. Without a key, public lookups use
the linked channel's token instead, which works for public data too, except
**comments**: Google lists comments to a read-only login only through an API key
(through OAuth it requires a read-write scope DAWN doesn't ask for).

---

## What the assistant can ask

| Action | Returns |
|---|---|
| `overview` | subscribers, lifetime views; for the last `days` (default 28): views, watch time, average view, subscribers gained/lost, likes/comments/shares, estimated revenue with RPM and CPM, against the period before; views and watch time by content type |
| `uploads` | newest `count` videos: long / short / live (YouTube's `creatorContentType`), publish time in your timezone, duration, lifetime counts |
| `video` | one video: views in its first 7 and 30 days, views over time, average view duration and % viewed, retention curve (`audienceWatchRatio`, `relativeRetentionPerformance`), traffic sources, top YouTube search terms and external referrers, subscribers gained/lost, likes/comments/shares, subscribed vs not, devices, revenue/RPM/CPM, card performance |
| `compare` | uploads ranked by views in their first `days` (7 or 30), so new and old videos compare fairly; average and median per content type. Newest `count`, or those published `start`..`end` |
| `audience` | country shares and US %, age and gender, Shorts vs long-form, subscribed vs not, devices over `days` (default 90) |
| `media_kit` | average and median 30-day views of the last `count` long-form videos, US %, top countries, age and gender, average view, subscriber growth over 28 and 90 days |
| `reach` | thumbnail impressions, impressions CTR and end-screen clicks over `days` (default 28, max 60), for the channel or one video |
| `channel` | any channel by @handle, URL, `UC...` ID or name: subscribers, views, its newest videos with counts, uploads per week, average/median views by type |
| `comments` | a video's top or newest comments (needs the API key, step 4) |

Notes on the numbers:

- YouTube Analytics counts days in **Pacific time**, and the newest **2-3 days are
  incomplete**. A first-7/30-day window counts as complete only 3 days after it
  ends; until then it is marked partial and left out of `compare` averages and
  the media kit.
- Revenue needs the channel in the YouTube Partner Program and the revenue
  permission at linking; otherwise the tool says it's unavailable. RPM is
  computed as estimated revenue per 1,000 views.
- YouTube withholds demographics and some traffic details for small audiences.
- Public data has no Shorts flag: `channel` marks videos of 3 minutes or less as
  `short?`. Your own channel's types come from Analytics.
- `compare` with a date range searches your newest 50 uploads.

## Impressions and click-through rate

The **YouTube Analytics API has no impressions or impressions-CTR metric** (its
metric list has only ad impressions, card impressions and annotation impressions),
and **no end-screen metrics**. YouTube serves thumbnail impressions and CTR only
through the **YouTube Reporting API**: the `channel_reach_basic_a1` report
(`video_thumbnail_impressions`, `video_thumbnail_impressions_ctr` by day and
video), and end screens through `channel_end_screens_a2`.

The Reporting API works by scheduled jobs that produce one CSV per day. The first
time the assistant asks for `reach`, DAWN schedules both jobs on your channel
(this changes nothing visible on the channel). YouTube posts the first reports
within about **2 days**, backfilled with the **previous 30 days**, then one report
a day. Reports stay downloadable for 60 days (backfilled ones for 30), so `reach`
covers at most the last 60 days. A complete `reach` answer is kept for
3 hours; past that, or when some days couldn't be read, the reports are downloaded
again (one small file per day, over one kept connection).

## Quota

The YouTube Data API allows **10,000 units a day** per Google Cloud project.
Every call the tool makes costs 1 unit, except looking up a channel **by name**
(a search: 100 units); handles, URLs and IDs cost 1. The Analytics and Reporting
APIs have their own quotas. Responses are cached in memory (10 minutes for live
numbers, 12 hours for closed first-N-day windows), so
asking the same thing twice costs nothing. When the quota runs out the tool says
so; it resets at midnight Pacific.

## Troubleshooting

- **"No channel is linked"**: run `dawn-admin youtube auth`; check `[secrets.google]`
  has `client_id` and `client_secret`.
- **"Access was revoked or has expired"**: re-run `dawn-admin youtube auth`. If it
  happens every week, the consent screen is still in Testing (step 2).
- **`redirect_uri_mismatch`**: the redirect URI in the Google client and
  `redirect_url` in `secrets.toml` must match exactly
  ([GOOGLE_OAUTH_SETUP.md](GOOGLE_OAUTH_SETUP.md)).
- **"YouTube Analytics API has not been used in project ..."**: enable the API
  (step 1) and wait a few minutes.
- **Analytics for the wrong channel**: re-link and pick the right channel on
  Google's account chooser.
