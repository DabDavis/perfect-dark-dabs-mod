# pdlobbyd - the netplay lobby

Rooms for online play: the briefing room list, the game lobby (teams, ready,
chat, the host's LAUNCH and its countdown), the join ticket the host checks,
and a UDP rendezvous so a host and a joiner behind NAT can punch through to
each other. The plan of record is `~/perfect-dark/PLANS/NETPLAY.md` (Lobby).

It is not the game server. The match runs on the host's machine (listen
server or `--dedicated`); the lobby only says who intends to play together,
and the host decides who connects by checking the **join ticket** with the
room secret it was handed at create time - it never calls back here during a
match.

Stdlib only, Python 3.7+, like pdghostd. Everything is in memory: a restart
empties the lobby, and hosts re-create their rooms (the client treats `401` as
"sign in again" and `410` as "join or make the room again").

## Why asyncio and not ThreadingHTTPServer

Almost every request is a long-poll: each member of each room sits in one for
up to 25 s, all the time. With a thread per connection the thread count is the
player count, and a cap on threads is a cap on players that a few idle sockets
can fill. Here a parked poll is a coroutine and an `asyncio.Event`. Measured:
84 full 12-player rooms with 1008 polls parked at once cost ~12 MB of RSS and
two threads (the loop, plus the four-worker pool that only runs pdghostd
logins). Every room mutation runs on the one loop thread, so the room state has
no locks. The cost is a small HTTP/1.1 reader of our own - request line,
headers, `Content-Length` body, keep-alive - which is all nginx sends upstream.
Chunked bodies get `411`; nginx buffers and sends a length.

## Accounts

The same accounts as Ghost Trials. `POST /login` forwards `{username, pin}` to
pdghostd's own `/login` over `http://127.0.0.1:8090` with the player's address
in `X-Real-IP`, so pdghostd's limiter (8 wrong PINs per address, the hot
account slowdown, known addresses) counts the player and not this process.
That is the least coupled option: pdghostd stays the only thing that opens
`ghosts.db`, its schema and PBKDF2 parameters can change without this file
knowing, and this unit needs no path into `~/pdghosts`. A good PIN becomes a
lobby **session** (128-bit random, 12 h sliding, four per account), so the PIN
is checked once and not on every room action. If pdghostd is down, sign-in
answers `502 account server unavailable`; sessions already issued keep working.

`PDLOBBYD_AUTH=open` takes any valid name without a PIN - for a LAN copy or a
test copy only, since anyone can be anyone.

## HTTP API

Behind nginx at `https://dabdavis.com/pdlobby/` (the proxy strips the
prefix). Every reply is JSON, `{"ok": true, ...}` or
`{"ok": false, "error": "<sentence to show the player>", ...}` with a status
code. Two credentials:

- **session**: `Authorization: Bearer <32 hex>` from `/login`; needed to create
  or join.
- **member token**: `X-PD-Member: <32 hex>` from create/join; needed for
  everything under `/rooms/<id>/` except `join`. Per room, 128-bit random.
  It is only ever sent over HTTPS - never in a UDP datagram (REGISTER is
  signed with the separate `udp_key` instead).
  Any well-formed token that is not a live seat in that room answers `410`
  with `"reason": "gone"`; for two minutes the `error` says why
  (`"the host removed you from the room"`, `"you timed out of the room"`,
  `"the host stopped responding"`, `"the host closed the room"`,
  `"you joined another room"`), after that `"you are no longer in this
  room"`. For 30 minutes after the lobby starts, a token it never handed
  out (a seat from before a restart) is told the restart notice instead:
  `PDLOBBYD_RESTART_NOTICE`, or a line saying the lobby restarted and its
  rooms closed. The game shows a 410's `error` when it leaves the room. `403` is only ever a refusal of the
  action (`"reason": "host_only"` for host-only actions, `kicked`,
  `password`), never a dead token.

Request bodies are JSON objects, at most 8 KiB (`413` past it, unread). An
empty body is `{}`.

| Method + path | Who | Body / query | Reply |
|---|---|---|---|
| `GET /ping` | anyone | | `api`, `udp_port`, `auth`, `time` |
| `POST /login` | anyone | `username`, `pin` | `session`, `user`, `expires` (unix) |
| `POST /logout` | session | | |
| `GET /rooms?proto=&build=` | anyone | `proto` filters to that protocol; `build` adds `same_build` to each | `rooms: [summary]`, newest first |
| `GET /chat?since=N` | session | | `version`, `chat: [{v, user, text, t, system?}]` after `N` (every kept line for 0); see **Main menu chat** |
| `POST /chat` | session | `text` | `version` |
| `GET /players` | session | | `count`, `players: [{user, where, room?, room_id?, host?, spectator?}]` by name, at most 200; see **Players online** |
| `POST /rooms` | session | see **Create** | `room`, `token` (host's member token), `secret` (64 hex), `udp_id` (16 hex), `udp_key` (64 hex), `version`, `time` |
| `POST /rooms/<id>/join` | session | `proto`, `build`, `content`, `password`?, `spectator`?, `can_host`? | `room`, `token`, `udp_id`, `udp_key`, `version`, `time`; plus `ticket`, `ticket_expires` when the room is counting down or launched (a re-join of your own seat) |
| `GET /rooms/<id>/state?since=N&wait=S` | member | | see **State** |
| `POST /rooms/<id>/ready` | member (not host) | `ready` (default true) | `version` |
| `POST /rooms/<id>/team` | member | `team` 0-7, `spectator` | `version` |
| `POST /rooms/<id>/chat` | member | `text` | `version` |
| `POST /rooms/<id>/settings` | host | any create field but compat/dedicated | `version`; unreadies everyone, cancels a countdown |
| `POST /rooms/<id>/kick` | host | `user` | `version`; the user cannot rejoin this room |
| `POST /rooms/<id>/launch` | host | `force`?, `cancel`? | `version`, `countdown` (s) |
| `POST /rooms/<id>/reopen` | host | | back to `open` after a match, nobody ready |
| `POST /rooms/<id>/leave` | member | | a host leaving hands the room on (**Host migration**), or closes it when nobody can host |
| `POST /rooms/<id>/heartbeat` | host | `endpoints`?, `seated`? (API 6) | `version`, `time`; every 5 s; 15 s without one hands the room on (or closes it) |
| `POST /rooms/<id>/ticket` | member | | a fresh `ticket`, `ticket_expires`, `time`; `409` (`reason: not_started`) while the room is open |
| `POST /rooms/<id>/netinfo` | member | `path` (`lan`/`direct`/`punch`/`relay`/`none` or null), `ping` (0-9999 ms or null), `can_host`? (bool), `nat`? (`open`/`nat`) | `version`; the member's own report of how it reaches the host, shown in every roster; the host's path and ping are ignored; `can_host` and `nat` rank it as the next host; 8 / 10 s per member |
| `POST /rooms/<id>/hostlost` | member (not host) | | `version`; its game lost its connection to the host (**Host migration**) |
| `POST /rooms/<id>/relaunch` | host | | `version`; a host that took a launched room over listens now: the launch is its own (`409` unless migrating) |
| `POST /rooms/<id>/decline` | host | | `version`; a host that cannot host after all hands the room on and stays a member (the room closes when nobody else can) |

**Create** (`POST /rooms`): `name` (required, 1-32), `password` (0-16
printable, "" = none), `max_humans` 2-12 (default 4), `stage`, `scenario`
(<= 32), `sims` 0-80 (the game's `MAX_BOTS`), `region` (<= 16, self-reported, shown in the list),
`mod` (<= 127) and `ge` (<= 15) as the summary lists them,
`rules` (object, <= 24 keys `[a-z0-9_]{1,24}`, values bool / 32-bit int /
string <= 32: the summary the lobby shows, never applied by the lobby;
a co-op mission room sends `stage` = the mission's name, `scenario` =
"Co-op Agent" and the like and `rules.stage_key` = `mission:NN` (Perfect
Dark's), `mission:ge:NN` (a conversion's: `ge`, `gf64`, `tnd64`) or
`campaign:ge` (a campaign room, `stage` = the game's name, `scenario` =
"Campaign"), nothing the lobby treats apart),
`endpoints` (<= 4 `"a.b.c.d:port"` / `"[v6]:port"` the host listens on: LAN,
public, UPnP; a malformed one is a `400`, and a well-formed one whose address
is neither private-range nor the address the request came from is quietly
dropped, so a host cannot point its joiners at a third party), `dedicated` (the host is a server, not a player: it takes no
human seat), and the compatibility triple `proto` (1-65535), `build`
(`[A-Za-z0-9._+-]{1,40}`, the VERSION_HASH), `content` (8-64 hex, the session
content hash). Making a room leaves any room the account was in.

**Join** refuses, with the reason in `reason` and a readable `error`:
`proto` (`"this room runs netplay protocol 3 and your game has 2 - one of you
needs to update"`), `content` (`"this room's game content differs from yours
(ROM, mods or added content) - load the same set as the host"`), `password`,
`kicked`, `full`, `started` (during the countdown only: a launched room takes
joiners, players and spectators, into the match in progress, protocol 9). `build` is not compared - it is listed (`same_build`) so the client can
warn. Joining a room you are already in returns the same token. Joining
another room leaves the first.

**Room summary** (list and `state.room`): `id` (8 hex), `name`, `host`,
`stage`, `scenario`, `mod` (<= 127, the mod the host plays with, which a
joiner's game loads from its own copy, never from the lobby), `ge` (<= 15,
the GoldenEye ROM hack mode the room is in, as a conversion tag), `humans` (non-spectators, host included unless
dedicated), `max_humans`, `spectators`, `max_spectators` (2, the game host's `NET_MAXSPECS`), `sims`,
`locked`, `proto`, `build`, `content`, `created` (unix), `state`
(`open`/`countdown`/`launched`), `dedicated`, `region`, `host_rtt_ms`,
`host_epoch` (1 its maker, one more at every migration), `migrating`
(launched, its new host not listening yet), `prev_host` (who hosted
before the last migration, "" none).

**Ping hint**: `host_rtt_ms` is the lobby's own UDP round trip to the host's
registered socket (PROBE every 10 s, smoothed), null until the host registers
and answers. A client estimates its ping to a room as its own ECHO round trip
to the lobby plus `host_rtt_ms` - an upper-ish bound that never puts a host's
address in a public list. When its ECHO gets no answer (UDP to the lobby
blocked) the game estimates its own leg from the `GET /rooms` round trip
instead and marks the figure `~`. Addresses are only ever given to members: the
roster says `udp: true/false`, the endpoints come in `launch` and in PEER.

**State** (`GET /rooms/<id>/state?since=N&wait=S`): if the room's `version`
is greater than `N` it answers at once; otherwise it parks up to `S` seconds
(default and cap 25). One parked poll per member: a new one answers the old
one at once. At most 24 parked per address (`429` past that) and 1200 in all
(past that it answers at once), which leaves connections free for heartbeats,
joins and creates when polls are at the cap. A live member's polls are
charged to a bucket of its own (10/s, burst 30), not to its address, so a
room's burst of changes waking everyone - or a LAN party behind one address -
does not spend the address's request bucket. A member with a poll parked is
never reaped. Reply:

```json
{"ok": true, "version": 17, "time": 1791148005,
 "room": {"id": "0a1b2c3d", "...": "summary"},
 "rules": {"time_limit": 10},
 "members": [{"user": "dab", "team": 0, "ready": true, "spectator": false,
              "host": true, "udp": true, "path": null, "ping": null, "can_host": true}],
 "chat": [{"v": 15, "user": "dab", "text": "gl hf", "t": 1791148000}],
 "countdown": {"remaining": 3.2, "forced": false},
 "launch": {"at": 1791148010, "endpoints": ["192.168.1.5:27100"],
            "public": "203.0.113.9:51234"},
 "you": {"user": "joiner", "host": false, "spectator": false,
         "udp_id": "...", "udp_key": "...",
         "ticket": "...", "ticket_expires": 1791148310}}
```

`path` and `ping` are what that member last reported with `netinfo`
(null until it does): the rung of the game's connectivity ladder that
reached the host and the round trip it measures over it. A report moves the
version only when the path changes or the ping moves by 10 ms or more, so a
member's ping does not wake the whole room every few seconds.

`you.udp_id` and `you.udp_key` are the seat's rendezvous credentials (a
migration renews a new host's key and a declining host's), and a host's
`you` carries `secret`, the room secret as 64 hex: how a member that took
the room over learns the key it checks tickets with. `launch` is null
while the room is `migrating`.

`chat` holds only lines posted after version `N` (the last 50 are kept), so a
client passes back the `version` it last saw. The server's own lines carry
`"system": true` (**Server notices**). `countdown` is null unless
counting down; `launch` null unless launched (`public` is where the host's UDP
socket was seen by the rendezvous, null if it never registered; a change of
it, or of any member's `udp`, moves the version and wakes the polls).
`you.ticket` is a fresh ticket on every non-host reply during countdown and
after launch. `time` is the lobby's unix clock: the host keeps the offset to
its own and checks ticket expiry in lobby time.

**Launch**: host only. Refused (`409`, with `waiting: [names]`) unless every
non-spectator, non-host member is ready, or `force: true`. Starts a 5 s
countdown; an unready, a leave or a kick cancels it unless forced; `cancel:
true` cancels it; settings cancel it. When it runs out the room is `launched`.

**Reaping**: a host silent for 15 s (no heartbeat) hands the room on (or
closes it, **Host migration**); a member
with no request for 30 s and no poll parked is removed - except while the
room is `launched`: then only the host's heartbeat counts, nobody is reaped,
and a member whose game crashed can re-join its seat for a new ticket (the
roster is what the host admits against); from API 6 one the host's `seated` no
longer names is reaped then too (**Seats in a running match**). `reopen` gives every member a fresh
30 s. A client should still keep its state poll running through the match:
that is how it hears the room close.

## Main menu chat

API 4. One chat for everyone signed in, whether in a room or not: the game
shows it on its Briefing Room, the page of rooms, in place of what used to be
a status window there (the owner, 2026-10-11: "the small bottom right window
that says Lobby, let's make that a Main Menu Chat"). Lines are cleaned and
cut as a room's are (`CHAT_MAX`), said at most `chat_window` (6 in 10 s) per
account rather than per seat, and the last `chat_keep` (50) are kept; a
restart empties it, as it empties the rooms. Reading is a plain poll on the
version (`since`), no parked waits: the game asks every two seconds while the
page is up, well inside the request rate. A server before API 4 answers 404,
and the game says so in the window.

## Server notices

API 5. A line from the server itself, said to everyone at once: it goes in
every room's chat and in the main menu's, as `"user": "Server"` with
`"system": true`, which only the server ever sets (a player named Server is a
player). Every parked poll wakes with it. The game shows a room's notice in
the match's chat as well, in the notices' colour, for twice a line's time
(nethud.c `netHudServerNotice`); in the Game Lobby's chat and the Briefing
Room's it is drawn in that colour too. A game from before API 5 shows it as a
chat line from "Server" in its Game Lobby, and not in a match.

It is said on the notice port, `admin_port` (`PDLOBBYD_ADMIN_PORT`,
`--admin-port`; 8092, -1 for none), which is bound to 127.0.0.1 whatever
`host` is, never proxied, and serves nothing but this. Whoever can open a
socket on the box can say a notice; there is no other check. A port already
taken leaves the lobby running without notices (logged).

```sh
ssh sdg@10.6.0.1 'curl -s -X POST -d "{\"text\": \"Restarting Server for Update in 1 minute, apologies for the inconvenience!\"}" http://127.0.0.1:8092/notice'
```

`{"ok": true, "rooms": N}`; `400` for nothing to say (cleaned and cut as a
chat line). Stopping the lobby (systemd's stop and restart are a SIGTERM)
says `shutdown_notice` (`PDLOBBYD_SHUTDOWN_NOTICE`, "Restarting Server for
Update, apologies for the inconvenience!", the owner's words) to every room
there is and waits `shutdown_grace` (2 s) for the polls to carry it before
the rooms close. A restart is then told to the seats from before it by the
410 (`restart_notice`, "HTTP API" above): the game shows that when it leaves
the room. For a warning a while ahead, say a notice first, wait, then
restart.

## Seats in a running match

API 6. A launched room takes joiners while its match runs (the host seats
them in the match in progress), but the room's own count (`humans()`, members
who are not spectators) only fell when a member left: nobody is reaped while a
room is launched (a game may stop polling in a match, and a crashed player
must still be on the roster to come back within the host's hold). So a
member whose game crashed or dropped mid-match kept its room seat to the
match's end and a newcomer heard "the room is full" while the match had an
open seat (F3 20261012-020922, dab).

Now the host's heartbeat carries `seated`: the accounts its session has (each
client connected under a name, player or spectator, and each seat held for a
dropped player within its hold; netsession.c `netSessionHostAccountsJson`).
While the room is launched and that list is fresh (`seated_fresh`, 16 s, from
the current host), a non-host member not on it, with no poll parked and
nothing from it for `member_timeout` (30 s), is removed ("gone from the host's
match; seat freed"): its seat is the room's again and a newcomer joins into
the match in progress. A member still polling is never removed this way (a
joiner connecting, a member back in the Game Lobby after End Game - the game
offers it back into the match). A host without `seated` (older games), a
stale list, or a list from a host since replaced reaps nobody mid-match, as
before. A new launch forgets the last one's list.

## Players online

API 7. Who is signed in to the lobby now and where they are, for the game's
Players Online list on its Briefing Room (the owner, F3 20261012-115245: "a
button to show players online in the main menu"). `GET /players` with a
session answers every account once, sorted by name (case folded):

```json
{"ok": true, "count": 3,
 "players": [{"user": "dab", "where": "menu"},
             {"user": "joiner", "where": "room", "room": "Dab's Room", "room_id": "0a1b2c3d",
              "host": false, "spectator": false},
             {"user": "ZaileX", "where": "match", "room": "Join ZaileX", "room_id": "4e5f6a7b",
              "host": true, "spectator": false}]}
```

- `"room"`: a member of a room that is open or counting down (its Game
  Lobby); `"match"`: a member of a launched room (its match is on, until its
  host reopens the room after it). `room` is the room's name as the list
  shows it, `room_id` its id, `host` and `spectator` the member's seat. A
  dedicated room's host is a server, not a player, and is left out.
- `"menu"`: an account in no room whose session asked the lobby for
  anything in the last `presence_ttl` (60 s). The game's Briefing Room asks
  for the main menu's chat every 2 s, so that is where such a player is (or
  a page on from it, Create Room, for up to a minute); a game that left the
  online pages or quit drops out a minute later, and a `logout` at once.
- `count` is every one of them; the list holds the first `players_max`
  (200) by name.

Nothing else about anyone: no address (the per-address limits key on one,
the list never shows it), no session, token, path or ping. The names are the
ones the lobby let sign in and the room names the ones it let be made, so the
name filter (**Names and chat that offend**) has passed them all: its lists
are this process's, and a change to them is a restart, which empties the
sessions and the rooms. A plain request on the request bucket, no parked
wait: the game asks once as the list opens and every 5 s while it is up. A
server before API 7 answers 404, and the game says the lobby has no list.

## Host migration

A room outlives its host (the game's side: `port/src/net/netmigrate.c`,
CLAUDE-notes/netplay.md "Host migration"). The room goes on when its host
leaves (`leave`, or a `join`/`create` elsewhere), stops beating for
`host_timeout` (15 s), or is reported lost (`hostlost`) within
`hostlost_keep` (20 s) by more than half the playing members and at least
`hostlost_votes` (2) of them, while the lobby has heard nothing from the
host for `hostlost_grace` (12 s): no heartbeat, and nothing from its
registered rendezvous socket (a REGISTER, a PROBE_REPLY). The game sends
its heartbeat every 5 s from a thread of its own (never behind its queue
of other requests, with a 4 s timeout), so 12 s is two missed beats and
some; reports never move a room off a host that is still there, and one
member's word never moves a room at all - a room of two waits for
`host_timeout`. A crashed host in a room of three or more is handed on
7-12 s after it went (both members report it at their ENet timeout, ~5 s),
in a room of two 10-15 s after.

The next host is a member, never a spectator, whose game said it can host
the room (`can_host` in join and netinfo: it has the room's mod and
conversion, its own or one the host served it) on the room's build. Of
those, ranked on what the lobby saw itself wherever it can: no NAT first
(the member's `nat` "open", counted only while the rendezvous has it
registered and it plays through none of the lobby's relays), then a path
to the old host that was LAN, direct or punched before a relayed or
pathless one (a member whose traffic goes through one of the lobby's
relays is relayed, whatever its `path` says), then the lobby's own round
trip to the member's registered socket (a PROBE every `probe_interval`,
as the host gets; games before 2026-10-08 never answer one, and a member
without a lobby-measured round trip comes after every member with one,
on its own reported ping), then the longest in the room. When there is
none the room closes as it always did (so a game that never sends
`can_host` keeps the old behaviour).

Taking over (`promote`): the new host is ready and not a spectator; the
room gets a new secret (the old host could go on minting tickets
otherwise), the new host a new UDP key and no registration (a REGISTER
still on its way from its member socket must not be taken for its host
socket's), every pair a new punch cookie (each member's ladder starts
over toward the new host), and every relay closes; a countdown is
cancelled, everyone else unreadied, `host_epoch` counted up, `prev_host`
set, a dedicated room becomes a listen one, and the endpoints are
forgotten. A launched room stays launched but `migrating`, with no
`launch` in its state, until the new host has registered its new socket
and says `relaunch`: the launch is then a new one (`at` moves on), which
the members connect to with tickets for the new secret. A host that took
over a launched room whose match was over says `reopen` instead. A new
host that cannot host after all (its port would not open) says `decline`:
the room goes to the next, and it stays a member. The old host's token
answers 410 with "you left the room" or "you stopped responding; another
player hosts the room now"; it can join again as a member.

## Join ticket

ASCII, five fields joined by `|`:

```
<user>|<room>|<expiry>|<nonce>|<mac>
joiner|0a1b2c3d|2000000000|abababababababababababababababab|4985ec2a...8a01
```

| Field | Format |
|---|---|
| user | the account name, `[A-Za-z0-9_.-]{3,15}` (cannot contain `\|`) |
| room | 8 lowercase hex, the room id |
| expiry | unix seconds on the lobby's clock, decimal, exactly 10 digits `[1-9][0-9]{9}` (issued + 30 s) |
| nonce | 32 lowercase hex, 128 random bits, unique per ticket |
| mac | 64 lowercase hex = HMAC-SHA256(key, msg) |

- **key**: the room secret's 32 raw bytes (`secret` from create is them as 64
  hex; hex-decode it).
- **msg**: the ASCII bytes of the first four fields exactly as sent, with
  their three `|`: `joiner|0a1b2c3d|2000000000|abab...ab`.
- Exactly 10 expiry digits, so a ticket is at most 133 bytes
  (`TICKET_MAX`) and the expiry always fits a u64.

Tickets are only issued from the countdown on: in the `join` reply when
re-joining a counting-down or launched room, on every state reply then, and
from `/ticket` (refused while the room is open). Each lives 30 s - the connect
window - and the lobby cannot take one back, so **a valid mac is not a seat**.
The host accepts a CONNECT's ticket only if all of these hold:

1. It matches the format above exactly (five fields, each its pattern, no
   trailing bytes).
2. The recomputed mac equals the given one, compared in constant time.
3. `room` is the host's own room id.
4. `expiry > lobby_now`, where `lobby_now` is the host's clock plus the offset
   it keeps from the `time` field of its own state replies (a host's clock can
   be minutes out).
5. `user` (compared case-insensitively) is in the room's **current roster**
   from the host's own state poll, as a non-host member. The host keeps that
   poll running through the match; a kick or a leave moves the version, so the
   host hears of it within a round trip.
6. The nonce is not in its accepted set (kept until each nonce's expiry). This
   stops only a byte-identical replay: a member gets a fresh nonce on every
   state reply. The game's set holds 64 nonces, and one user at most 4 of
   them (accepted joins in a ticket's 30 s life): a member reconnecting over
   and over waits for its own oldest to expire rather than filling the set
   and turning everyone else's join away. Nothing live is evicted.

Then **one seat per user**: a good CONNECT for a user who already holds a seat
replaces that seat (a restarted game) instead of taking a second one. And
when a user leaves the roster (kicked, left, room closed), the host drops that
user's connected peer. The player's name is the ticket's `user`, not anything
else CONNECT says. `verify_ticket()` in `pdlobbyd.py` is the reference for 1-6
(`roster=` for 5); `TicketTests.test_known_vector` pins one vector (key =
bytes `00 01 .. 1f`, the message above) at
`4985ec2af1530d6054140a70be302817cb3d097494cdad12dbec75ed3e9f8a01`.

## UDP rendezvous

UDP port 27101 (`PDLOBBYD_UDP_PORT`) on every address. Both the host and
the joiners send from **the same socket ENet will use**, so the NAT mapping
the lobby sees is the one a peer must punch to.

Every datagram starts with six bytes:

| Offset | Size | Value |
|---|---|---|
| 0 | 4 | magic `50 44 4c 42` ("PDLB") |
| 4 | 1 | version, `01` |
| 5 | 1 | type |

Integers are big-endian. An **endpoint** is `family u8` (`04` or `06`), the
address (4 or 16 bytes), `port u16`.

| Type | Dir | Body after the header |
|---|---|---|
| `01` REGISTER | C->L | `room u32`, `member id` 8 bytes (`udp_id` hex-decoded), `seq u32`, `count u8` 0-4, `count` endpoints: the sender's own LAN addresses, `mac` 16 bytes |
| `02` REGISTERED | L->C | `room u32`, endpoint: the sender as the lobby saw it |
| `03` PEER | L->C | `room u32`, `cookie` 8 bytes, `role u8` (0 host, 1 player, 2 spectator), `namelen u8`, name (ASCII, <= 32), `count u8` 1-5, `count` endpoints: the peer's public address as the lobby saw it first, then its LAN ones |
| `04` ERROR | L->C | `code u8` (1 = unknown room or member id, 2 = bad mac or stale seq), `room u32` |
| `05` ECHO | C->L | `nonce` 8 bytes, then padding to at least 40 bytes in all |
| `06` ECHO_REPLY | L->C | `nonce` 8, endpoint: the sender as the lobby saw it |
| `07` PROBE | L->C | `room u32`, `nonce` 8 (to a registered host) |
| `08` PROBE_REPLY | C->L | `room u32`, `nonce` 8, echoed back by the host |
| `10` RELAY_REQUEST | C->L | `room u32`, `member id` 8, `seq u32`, `mac` 16 (signed as REGISTER; 38 bytes) |
| `11` RELAY_OFFER | L->C | `room u32`, `relay id` 8, `port u16`, `namelen u8`, name (<= 15): the other end of the pair |
| `12` RELAY_BIND | C->R | `room u32`, `member id` 8, `relay id` 8, `proof` 8, `seq u32`, `mac` 16 (46 bytes) |
| `13` RELAY_BOUND | R->C | `room u32`, `relay id` 8, `flags u8` (bit 0 host bound, bit 1 joiner bound), `proof` 8 (27 bytes) |
| `14`-`1f` | | reserved for the relay |
| `20` PUNCH | game->game | `cookie` 8, `nonce u32`, `sent ms u32`, `flags u8` (23 bytes); the lobby drops it |
| `21` PUNCH_REPLY | game->game | the same, nonce and sent ms echoed |

**REGISTER signing**: `mac` is the first 16 bytes of HMAC-SHA256(key = the
32 raw bytes of `udp_key` from create/join, message = every byte of the
datagram before the mac, header included). `seq` is 1 for the first REGISTER
under a key and rises by at least one with every REGISTER sent; the lobby
accepts only a `seq` above the last it accepted, so a captured datagram cannot
be replayed from another address. The datagram ends exactly after the mac
(23 + 7..19 per endpoint + 16 bytes; 39 with no endpoints). A create, a join,
and a re-join of the same seat each hand out a new `udp_key` and start `seq`
again (code 2 means: fetch a new key by re-joining). Nothing in a REGISTER is
usable over HTTP: the member token never travels over UDP.

**LAN endpoints**: the lobby keeps only private-range addresses -
`10/8`, `172.16/12`, `192.168/16`, `169.254/16`, `fc00::/7` - and drops the rest
(public, loopback, multicast, CGNAT, v6 link-local which needs a scope id).
PEER therefore lists the peer's observed public address and private-range
candidates, nothing else. The game applies the same filter to what it punches,
so no member can aim another's game at a third party.

Flow:

1. A member (host or joiner) sends REGISTER once a second until it has both
   REGISTERED and, for a joiner, PEER. The host re-registers every 10-15 s
   for as long as the room lives, which keeps its NAT mapping and its
   registration (60 s) fresh.
2. When a joiner and the host are both registered, the lobby sends each a
   PEER describing the other. Both carry the same `cookie` (random per room
   and joiner) for their punch packets to carry, so each side can tell the
   other's probes from noise. A re-register re-sends the pair, at most once a
   second per pair. Spectators pair with the host too; joiners never pair
   with each other (the host is the only server).
3. Each side sends punch packets from its ENet socket to every endpoint in the
   PEER it got (LAN first is fine: same-LAN pairs connect there), then ENet
   connects on whichever answered, and CONNECT carries the ticket.
4. The host answers PROBE with PROBE_REPLY from the same socket; that is the
   list's `host_rtt_ms`. A client sends ECHO to time its own path to the
   lobby (and to learn its public address, STUN-like).

Anything that does not parse is dropped silently. Nothing the lobby sends in
answer to an unauthenticated datagram is larger than that datagram (ERROR is
11 bytes against a REGISTER of at least 39, ECHO_REPLY at most 33 against a
40-byte ECHO), so the port cannot amplify; PEER and PROBE only go to addresses
a signed REGISTER registered. A datagram without the magic and version is
dropped before it touches the limiter; the rest get 10 a second per source
address, burst 20. The per-source table holds at most 20000 addresses (about
4 MB): sources past that share one overflow bucket (200/s) until entries age
out after a minute idle, so forged source addresses cannot grow memory.

## The relay

For a pair whose NATs will not punch (a symmetric NAT on either side: a new
public port for every destination, so the port the rendezvous saw is not the
one the peer would have to answer). One UDP socket per (room, joiner) pair,
from `relay_ports` (`PDLOBBYD_RELAY_PORTS`, default `27110-27141`, `0` for
ports the kernel picks), so the host's game sees every relayed joiner at an
address and port of its own and ENet keeps them apart as peers. The game's
datagrams go through as they are: the relay adds no header and the host's
game needs nothing to accept a relayed player but the usual ticket.

1. The joiner, having heard nothing from the host 4.5 s after PEER (its game
   climbs this ladder as it enters the room, and again at once when the
   room starts counting down if it had found no path), sends
   RELAY_REQUEST (signed with its `udp_key`, a fresh `seq`) to the rendezvous
   port. The lobby opens the pair's relay (or finds the one it has) and sends
   RELAY_OFFER to the joiner (to where the request came from) and to the
   host's registered socket (at most twice a second). The offer to each names
   the other end.
2. Each end sends RELAY_BIND to the relay's port from its game socket. A
   BIND with a valid mac and a fresh `seq` from an address not yet proven is
   answered with a **proof** (the first 8 bytes of an HMAC of the relay id and
   that address under a key of this process) and nothing else; a BIND that
   brings the proof back makes that address the pair's end. BOUND's flags say
   which ends are proven. An end that binds from a new address (its NAT
   moved) gets nothing forwarded until it proves the new one.
3. From then on any datagram from one proven end is sent on, as it is, to
   the other from the relay's port - except PDLB datagrams of types
   `10`-`1f`, which are the relay's own and never forwarded. Punch packets
   (`20`/`21`) go through, which is how the joiner checks the path and keeps
   measuring its ping over it.

So the relay never sends to an address that has not both signed for a
member of the pair and answered from where it says it is; a datagram from
anyone else is dropped unanswered; every answer to a BIND is smaller than
the BIND (27 against 46 bytes) and a forwarded datagram is exactly one for
one. ERROR code 3 refuses a request (the host not registered, or a cap).

Caps (`Config`), every one a drop, never a queue: a datagram over 1400 bytes;
per room 256 KB/s and 2000 datagrams/s through its relays; in all 2 MB/s and
8000 datagrams/s; at most 32 pairs at once, 16 in a room, 2 whose joiner
asked from one address (an IPv6 /64), one per account (one seat per
account), and at most 16 held by rooms still open, so a room that is
counting down or playing always finds one of the rest; each bucket holds
two seconds of its rate. A 4-player match is tens of KB/s per relayed joiner,
so a room's budget is several matches' worth and the global one is what a
1-vCPU box shared with other services can spare. Measured on the dev desktop
(one 200-byte datagram stream through one relay, the lobby in its own
process): 5000/s cost 22% of a core, 10000/s 39%, 20000/s 69%, nothing
dropped - so the 8000/s cap is about a third of a desktop core, more on the
VPS's slower vCPU. A relay both of whose ends have not bound within 10 s
of its opening is closed; once bound, only datagrams it forwards keep it
open (the game's punch packets go through every 2 s), and one with nothing
forwarded for 60 s is closed - asking for it again re-sends the offers and
holds nothing. A pair's relay also closes when its joiner leaves the room
or the host's going closes it. Each close logs the datagrams and bytes it carried
and how many it dropped.

## The connectivity ladder (the game's side)

`port/src/net/netrdv.c`. The game's ENet socket is the one both ends speak
from, so every mapping a NAT makes is one ENet's own packets then use: a
joiner opens it when the Online Game page opens (it times ECHO for the
list's PING column from there), a host uses its session's. In order:

| Rung | Answered when | Roster |
|---|---|---|
| LAN | a private-range address the host registered answers first | `LAN` |
| direct | the host's public address answers before the host has sent the joiner anything | `DIR` |
| punch | the same once the host has sprayed the joiner's addresses (1 s after PEER, for 3 s) | `NAT` |
| relay | nothing by 4.5 s: the relay above, checked with a punch packet through it | `RLY` |

The host tells a punch from a joiner simply reaching it by bit 1 of its
PUNCH_REPLY's flags (it had sprayed that joiner already). At launch the
member connects ENet to whichever address answered, with its ticket; the
punch packets go on every 2 s as pings, which keep the NAT mappings and the
relay alive between matches and are the ping the member reports with
`netinfo`. If nothing answers in 16 s, or the rendezvous never does (no
REGISTERED in 5 s, or no PEER for the host in 10 s), the ladder fails and a
launch goes straight to the host's advertised endpoints without waiting on
it. At launch the member tries, in order, the ladder's path, every endpoint
the host advertised, then the public address the rendezvous saw. The
ladder's path and the last address get the full 30 s to answer, the other
fallbacks 8 s each, so a LAN address that is not reachable from here no
longer ends the join; a host still loading (refused STARTED) is retried at
the address that answered. A failed ladder is tried again every 20 s while the member
stays in the room (a relay may have freed up); an ERROR 3 to a relay request
spaces the next request 5 s out. The member's lobby socket only dials out:
it drops inbound ENet connects, so strangers who learn its public endpoint
cannot hold its peer slots. `tools/ci/netnattest.sh` builds the cases out of
network namespaces and nftables NATs (cone, cone, symmetric, public, and a
member whose rendezvous traffic is dropped) and plays a match over each.

## Limits

| What | Limit |
|---|---|
| Body | 8 KiB (`413`); headers 16 KiB (`431`) |
| Address | every per-address limit (HTTP and UDP) counts an IPv4 address, or an IPv6 address's /64 |
| Requests per address | 12/s, burst 60 (`429`); a member's state polls 10/s, burst 30 per member instead |
| Sign-ins per address | 10 / 5 min, plus pdghostd's own |
| Rooms | 200 in all (`503`), 4 live per address, one per account (making one leaves the last), 6 created / 10 min per address and per account |
| Joins per address | 30 / min; wrong passwords 5 / 5 min per address per room |
| Members | 2-12 humans + 2 spectators per room (the game host takes two); one room per account |
| Chat | 120 chars, 6 lines / 10 s per member, last 50 kept |
| Parked polls | one per member, 24 per address, 1200 in all; connections 1500 (unit `LimitNOFILE=4096`) |
| Tickets | 30 s, only from the countdown on |
| UDP sources tracked | 20000, then one shared overflow bucket |
| Relays | 32 pairs, 16 per room, 16 in open rooms, 2 per joiner address, 1 per account; 256 KB/s + 2000 datagrams/s per room, 2 MB/s + 8000/s in all; 1400-byte datagrams; both ends bound in 10 s; 60 s without forwarding |
| Sessions | 5000, four per account and 64 per address (the oldest goes), 12 h sliding |
| Host migration | `hostlost` carries with more than half the players and at least two, the host silent 12 s; else the 15 s heartbeat timeout |

Names, room names, stage/scenario/region strings, rules strings and chat are
cut to printable ASCII (anything else becomes a space), whitespace folded,
then cut to length: they are drawn in the game's font on other players'
screens. Passwords and the HMAC use `hmac.compare_digest`. Tokens, secrets
and nonces come from `os.urandom`.

## Testing it

```sh
python3 tools/pdlobbyd/test_pdlobbyd.py
```

121 cases in about forty seconds, each against its own server (an event
loop on a background thread, HTTP and UDP on ports the kernel picks, timeouts
cut to fractions of a second): create/list/filters, validation, join with
password, the protocol and content refusals, the wrong-password limiter, full
rooms and spectators, ready/team/chat with sanitising and the chat limiter,
the players online list (where each is, one line an account, a dedicated host
left out, no address or token in it, presence lapsing and back, signed out,
the reply's cap),
host-only settings (refused settings leave the room untouched) and kick, the
launch countdown (refused while unready, cancelled by an unready, forced, run
out into launched with filtered endpoints and a ticket, reopened), leaving,
one room per account, a host leaving for another room, dedicated hosts,
host migration (the room handed on when its host leaves, the pick order -
no NAT, path, ping, spectators and members that cannot host passed over,
another build passed over -, nobody able closes it, a dedicated host's
room to a player, a launched room migrating until relaunch with tickets
for the new secret only, a countdown cancelled, decline passing it on and
closing it when nobody is left, the new host's REGISTER under its new key
and the old key refused, new cookies; a silent host handed on, half the
players' reports with a missed heartbeat, never with a live one, never
one lone member's, never while the host's rendezvous socket answers; the
pick on the lobby's own round trip and its own relays before a member's
word), the relay held only by traffic (unbound relays closed, asking again
holding nothing, the per-address and open-room caps), IPv6 limits on the
/64, sessions per address, the per-account create window,
long-poll wakeup on a change (and on a UDP registration), timeout, room close,
the parked-poll cap, one poll per member, polls per address, polls charged per
member, host and member reaping (none during a match; a parked poll keeping a
member), dead tokens as 410, the ticket (known vector, 10-digit expiry and
133-byte cap, expiry, tampering every field, wrong key and room, roster,
malformed, replay, a kicked player off the roster, none before the
countdown), the rendezvous over real UDP sockets (signed REGISTER ->
REGISTERED -> PEER both ways, matching cookies, a sniffed REGISTER replayed or
re-sequenced refused, the UDP key no HTTP credential, a re-join's new key,
public LAN claims dropped, ERROR, junk dropped, ECHO, PROBE -> `host_rtt_ms`),
the relay (offers to both ends, no forwarding before both ends prove their
address, opaque datagrams and punch packets both ways from the relay's port,
strangers neither forwarded nor answered, a replayed BIND refused, oversize
dropped, a moved end re-proven, refused requests, closed with its member,
the per-room datagram cap, the pair cap, idle reaping), the members' path and
ping reports, the UDP rate limit and its bounded table, the HTTP rate limits, the body and
header caps, chunked bodies, keep-alive, and sign-in through a stub pdghostd
(forwarded `X-Real-IP`, refusals passed through, the account server down,
logout). Nothing outside 127.0.0.1.

## Running it

On the ghost server's box (`sdg@10.6.0.1`, dabdavis.com, since 2026-12-21;
`sdg@10.8.0.1`, texturepacks.art, before that): the
script is `/home/sdg/pdlobbyd.py` (kept byte-identical to this folder's, as
pdghostd's is), the unit `/etc/systemd/system/pdlobbyd.service`, the nginx
`upstream pdlobbyd` and `location ^~ /pdlobby/` in `/etc/nginx/nginx.conf`
beside pdghostd's block, and the UDP rules in `/etc/nftables.conf` (`udp dport
27101 accept`, `udp dport 27110-27141 accept`, before the chain's final drop).
The game reaches it as `https://dabdavis.com/pdlobby` (its ghost server's
host with `/pdlobby`, netlobby.c). nginx's `worker_connections` is 1024 on one
worker there: about 500 parked polls before it refuses everyone, pdghostd
included; raise it before a real crowd. A redeploy is `scp` the script over,
`python3 -c "import ast; ast.parse(open('/home/sdg/pdlobbyd.py').read())"` on
the box, `sudo -n systemctl restart pdlobbyd` (rooms are in memory: a restart
empties them; from API 5 the rooms are told first, "Server notices" above).
`journalctl -u pdlobbyd -f` for the log.

The unit binds the UDP side to the box's public address (207.244.253.29),
not 0.0.0.0. A socket on every address answers from whichever address the
reply's route picks: a game on the box's WireGuard (a peer whose
`AllowedIPs = 0.0.0.0/0` sends everything, the lobby's public address
included, down the tunnel) sent REGISTER to the old box's 104.156.237.19 and heard
REGISTERED from 10.8.0.1, which netrdv.c drops as not the rendezvous's, so
its ladder gave up ("the lobby's rendezvous did not answer") and it never
punched or relayed. Bound to the public address, the answer leaves from it
on whichever interface. If the box's address changes, change the unit.

```sh
scp tools/pdlobbyd/pdlobbyd.py sdg@10.6.0.1:~/pdlobbyd.py
scp tools/pdlobbyd/pdlobbyd.service sdg@10.6.0.1:/tmp/
ssh sdg@10.6.0.1 'sudo cp /tmp/pdlobbyd.service /etc/systemd/system/ &&
    sudo systemctl daemon-reload && sudo systemctl enable --now pdlobbyd'
```

Then the nginx location beside pdghostd's (same server block), and
`sudo nginx -t && sudo systemctl reload nginx`:

```nginx
# http {} level, beside the server block: lets idle upstream connections be
# reused instead of opened per request. `Connection ""` below only matters
# with this block.
upstream pdlobbyd {
    server 127.0.0.1:8091;
    keepalive 32;
}

location /pdlobby/ {
    proxy_pass http://pdlobbyd/;
    proxy_http_version 1.1;
    proxy_set_header Host $host;
    proxy_set_header X-Real-IP $remote_addr;
    proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;
    proxy_set_header Connection "";
    # Long-polls park for up to 25 s; leave nginx room above that.
    proxy_read_timeout 40s;
    proxy_buffering off;
    client_max_body_size 16k;
}
```

**Check nginx's connection budget before deploying.** Each parked poll holds
two nginx connections (client side and upstream), and that budget is shared
with pdghostd and everything else on the box. Debian's default is
`worker_connections 768` with one worker on one vCPU - about 380 waiting
players before nginx refuses everyone, pdghostd included. Look with
`grep -n 'worker_connections\|worker_processes\|worker_rlimit_nofile' /etc/nginx/nginx.conf`
and raise `worker_connections` (e.g. 4096, with `worker_rlimit_nofile 8192`)
if the lobby is to hold more.

And UDP 27101 and the relay range 27110-27141 open inbound - in the host
firewall (`sudo ufw allow 27101/udp`, `sudo ufw allow 27110:27141/udp` if ufw
is in use) **and in the VPS provider's firewall, which the plan records as
unverified**. Check from outside with an ECHO:

```sh
python3 -c 'import socket;s=socket.socket(2,2);s.settimeout(3);s.sendto(b"PDLB\x01\x05"+b"n"*8+b"\0"*26,("dabdavis.com",27101));print(s.recvfrom(64))'
```

Like pdghostd it takes the client address from `X-Real-IP`, then the **last**
`X-Forwarded-For` element, so it must never be reachable over HTTP except
through the proxy - which `PDLOBBYD_HOST=127.0.0.1` ensures. The unit runs with
`ProtectHome=tmpfs` and no data directory: if the script lives anywhere but
`/home/sdg/pdlobbyd.py`, change `BindReadOnlyPaths=` or the unit fails to
start. `MemoryMax=128M` against a measured ~15 MB full lobby (plus at most
~4 MB of UDP limiter table). `LimitNOFILE=4096` keeps the 1500-connection
cap clear of the systemd default 1024 descriptors.

Configuration is environment (in the unit) or flags: `PDLOBBYD_HOST`/`--host`,
`PDLOBBYD_PORT`/`--port` (8091), `PDLOBBYD_UDP_HOST`/`--udp-host`,
`PDLOBBYD_UDP_PORT`/`--udp-port` (27101), `PDLOBBYD_RELAY_PORTS`/`--relay-ports`
(`27110-27141`; `0` for any), `PDLOBBYD_AUTH`/`--auth`
(`ghost`|`open`), `PDLOBBYD_GHOST_URL`/`--ghost-url`. Every other limit is an
attribute of `Config` at the top of the file.

Logs go to the journal: one line per room made, closed (with why) and
launched. `journalctl -u pdlobbyd -f`.

## Names and chat that offend (2026-10-12)

`name_offends()` (the same block as pdghostd's; `test_pdlobbyd.py` checks the
copies match) refuses an account name at `POST /login` (`403`, "that name is
not allowed" - pdghostd refuses it too, this is for an open LAN lobby) and a
room name at create and in settings (`400`, "that room name is not allowed").
Chat, the rooms' and the main menu's, is kept and handed out through
`chat_mask()`: a word that is a slur or an obscenity is starred letter for
letter (`you are a ****** lol`), and a line that spells one only across its
words (`n i g g e r`) is starred whole. The lists and how much of a name each
may hide in are at the top of the block.
