// The build is -std=c11, which is strict enough that unistd.h hides readlink().
// As in record.c, this has to come before the first system header.
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <PR/ultratypes.h>
#include "platform.h"

// Every system header this needs comes before the project ones, the way
// ghostnet.c orders its own. types.h does `#define bool s32`, and a system
// header that pulls in <stdbool.h> - mach-o/dyld.h does - puts bool back to
// _Bool underneath it. Included after update.h, that made every function
// declared there disagree with its definition below, on macOS only.
#ifdef PLATFORM_WIN32
#include <windows.h>
#include <process.h>
#else
#include <unistd.h>
#include <sys/stat.h>
#endif

#ifdef PLATFORM_OSX
#include <mach-o/dyld.h>
#endif

#include <sys/stat.h>
#include <time.h>
#include <SDL2/SDL.h>
#include "types.h"
#include "fs.h"
#include "system.h"
#include "sha256.h"
#include "ghostnet.h"
#include "update.h"
#include "versioninfo.h"
#include "langpack.h"
#include "config.h"

/**
 * See update.h for what this is. This file is the how.
 *
 * The shape is the ghost client's, because the problem is the same one: a
 * menu that has to stay responsive while something on the far side of the
 * internet takes its time. One worker thread, one job at a time, a mutex
 * around the result, and a menu that polls. The transport is the ghost
 * client's too - it is the port's only HTTP client and there is no reason for
 * a second.
 */

// Where releases are.
//
// Stable does not name a tag: "latest" is GitHub's own redirect to the newest
// release that is not a prerelease, so which release that is stays the
// server's decision rather than becoming a version comparison written here.
// Dev names its tag because the rolling prerelease is one tag that the release
// job keeps moving, and "latest" would never point at it.
#define UPDATE_REPO "https://github.com/DabDavis/perfect-dark-dabs-mod/releases"
#define UPDATE_URL_STABLE UPDATE_REPO "/latest/download"
#define UPDATE_URL_DEV    UPDATE_REPO "/download/dabs-mod-dev"

// The manifest, which is the only thing here that is not a file the CI already
// had a reason to build. It is written by the release job and read by this.
#define UPDATE_MANIFEST "update.txt"

// The patch notes, which the release job uploads beside the manifest. Unlike the
// manifest they are a courtesy: a release without them - every release cut
// before they existed - is a release with nothing to say, not a failed check.
// See patchnotes.c for the format and what the menu does with them.
#define UPDATE_NOTES "patchnotes.txt"

// Far more than the notes will ever be; it is here so that a redirect to
// something that is not the notes cannot fill memory before it is noticed.
#define UPDATE_NOTESMAXBYTES (512 * 1024)

// A whole copy of the game, so minutes rather than the twenty seconds a
// leaderboard gets. The manifest itself keeps the ordinary budget.
#define UPDATE_DOWNLOADTIMEOUT 600

// Bigger than any build has been. It bounds what a manifest may claim; what a
// download may actually deliver is bounded by the manifest's own figure, so a
// redirect to something else entirely is refused at the byte it goes past it
// rather than written to disk first.
#define UPDATE_MAXBYTES (192 * 1024 * 1024)

#define UPDATE_JOB_NONE    0
#define UPDATE_JOB_CHECK   1
#define UPDATE_JOB_INSTALL 2
#define UPDATE_JOB_SWITCH  3 // install the other channel's build (updateSwitchChannel())
#define UPDATE_JOB_AUTO    4 // check, and install what it finds (updateInstallInBackground())

/**
 * Where to look instead, when somebody is testing this.
 *
 * Empty means the release URL for this build's channel, which is what every
 * copy in the wild uses. Set, it replaces the whole base URL - which is how
 * the updater gets exercised at all, because the alternative is cutting a real
 * release to find out whether the code that replaces the game works.
 *
 * It is a bigger knob than Mod.GhostServer: that one decides where a PIN goes,
 * this one decides where a program comes from. Anything but loopback gets said
 * out loud in the log for that reason.
 */
char g_UpdateUrl[256] = { 0 };

static SDL_mutex *g_Lock = NULL;
static SDL_Thread *g_Thread = NULL;
static s32 g_Job = UPDATE_JOB_NONE;
static s32 g_State = UPDATE_IDLE;
static char g_Message[160] = { 0 };
static bool g_Staged = false;

// Where the new build was put, remembered rather than worked out again later.
// updateSelfPath() asks the operating system which file this process is running
// out of, and after the swap the honest answer is the one that was moved aside:
// on Linux /proc/self/exe follows the inode through a rename. Recomputing it at
// relaunch would start the build that was just replaced.
static char g_StagedPath[FS_MAXPATH] = { 0 };

// Set by Re-Download Update: treat the release as different from this build
// even when it is the same commit, so the whole download-verify-swap path can
// be run again without a commit being pushed to give it something to want.
// Cleared once an install has been through it.
static bool g_Force = false;

// Whether this process is the first run of a build that was just put in place.
//
// It has to survive the handover, and the only thing that does is a file: the
// process that swaps the binary is not the process that gets to say so, and
// between them there is an exec. So the swap leaves a marker beside the new
// build and the next start picks it up and removes it - which makes it true
// exactly once, however long it is until somebody actually starts the game.
static bool g_JustInstalled = false;

// The reply being written to disk, while it is being written. It is a file
// static rather than a local so the menu can ask how far along it is: len is
// counted up by the transport on the worker thread and read on the main one,
// which is a race with nothing at stake - the answer is a number on a screen,
// and a stale one is last frame's.
static struct ghostnetbuf g_Download = { NULL, 0, NULL, 0 };

// Raised by updateShutdown() so a transfer in flight gives up at its next
// read instead of the game waiting on it, windowless, for as long as the
// download budget allows. Only ever set, and only at shutdown.
static volatile s32 g_Cancel = false;

// What the last check found, and what an install afterwards acts on. Written
// on the worker under the lock and read by the menu, like everything else here.
static char g_Version[UPDATE_MAXVERSION + 1] = { 0 };
static char g_Commit[UPDATE_MAXCOMMIT + 1] = { 0 };
static char g_Asset[64] = { 0 };
static char g_Sha[65] = { 0 };
static u32 g_Size = 0;

// The other channel's latest build: stable's for a dev build, dev's for a
// stable one. Asked for alongside this channel's by a check the player made
// (never by the startup one), so the page can offer the switch. g_OtherKnown
// says whether the last check found it.
static struct updaterel g_Other;
static bool g_OtherKnown = false;
static bool g_OtherAsked = false;

// This channel's release's newest patch notes entry and its date, from the
// notes the check fetched; 0 and "" when it had none.
static s32 g_NotesNum = 0;
static char g_NotesDate[16] = { 0 };

// What the download in flight is expected to weigh, for the progress row.
static u32 g_DownloadTotal = 0;

// The release's patch notes as fetched, or NULL when the last check found none.
// The generation counts every change to them, so the menu can tell that the
// text it formatted is stale without comparing the text itself.
static char *g_Notes = NULL;
static u32 g_NotesGeneration = 0;

// Set for the check the update notice starts by itself at startup (see
// updateCheckInBackground()). Nobody asked for it, so a failure - no network,
// a timeout, a server that is down - is not news: the state goes back to idle
// and the Check for Updates page says what it said before anything was tried.
static bool g_Quiet = false;

// The build in place was put there by UPDATE_JOB_AUTO: the player asked for
// nothing, so quitting must quit rather than come back as the new build.
// Cleared by a player who presses Restart Now.
static bool g_StagedQuietly = false;

// The version UPDATE_JOB_AUTO leaves alone.
static char g_AutoSkip[UPDATE_MAXVERSION + 1] = { 0 };

static void updateSetResult(s32 state, const char *msg)
{
	SDL_LockMutex(g_Lock);
	g_State = state;
	snprintf(g_Message, sizeof(g_Message), "%s", msg ? msg : "");
	SDL_UnlockMutex(g_Lock);
}

/**
 * The file this process is running out of, asked of the operating system.
 *
 * Every platform will say, and saying is the only answer that is always right.
 * Building the name instead - the directory the game started from plus the one
 * CMake wrote - was wrong twice over. On Windows CMake appends .exe to
 * OUTPUT_NAME itself, so VERSION_BINNAME is the name without it and the file
 * that was looked for did not exist; and on any platform a player who renamed
 * their copy would have had the running one left alone and a stranger written
 * beside it.
 *
 * The reconstructed name is still the fallback, for a platform with no answer
 * to this question. It is a guess, and the failure it leads to is the one that
 * was reported: nothing to move aside.
 */
static bool updateSelfPath(char *out, u32 outsize)
{
#if defined(PLATFORM_WIN32)
	wchar_t wide[FS_MAXPATH];
	DWORD len = GetModuleFileNameW(NULL, wide, ARRAYCOUNT(wide));

	if (len > 0 && len < ARRAYCOUNT(wide)) {
		if (WideCharToMultiByte(CP_UTF8, 0, wide, -1, out, (int)outsize, NULL, NULL) > 0) {
			return true;
		}
	}
#elif defined(PLATFORM_OSX)
	uint32_t size = outsize;

	if (_NSGetExecutablePath(out, &size) == 0) {
		return true;
	}
#else
	ssize_t len = readlink("/proc/self/exe", out, outsize - 1);

	if (len > 0) {
		out[len] = '\0';
		return true;
	}
#endif

	{
		char dir[FS_MAXPATH];

		dir[0] = '\0';
		sysGetExecutablePath(dir, sizeof(dir));
		snprintf(out, outsize, "%s/" VERSION_BINNAME, dir);
	}

	return false;
}

/**
 * That path, with a suffix on the end for the copies that stand beside it
 * while the swap happens.
 */
static void updatePath(const char *suffix, char *out, u32 outsize)
{
	char self[FS_MAXPATH];

	updateSelfPath(self, sizeof(self));

	snprintf(out, outsize, "%s%s", self, suffix ? suffix : "");
}

/**
 * Pull one "build" line out of the manifest.
 *
 * The manifest is lines of words rather than JSON because it is written by a
 * shell script in the release job and read by this, and neither end gains
 * anything from braces. One line per target:
 *
 *     build x86_64-linux pd.x86_64-linux <sha256> <size>
 *
 * The target is VERSION_TARGET, which is the same string CMake put in the
 * binary and the release job puts in the manifest, so a build only ever
 * matches the file that was built for it.
 */
static bool updateParseManifest(const char *text, struct updaterel *out, char *err, u32 errsize)
{
	const char *at = text;
	char version[UPDATE_MAXVERSION + 1] = { 0 };
	char commit[UPDATE_MAXCOMMIT + 1] = { 0 };
	char asset[64] = { 0 };
	char sha[65] = { 0 };
	unsigned long size = 0;
	bool found = false;

	while (*at) {
		const char *eol = strchr(at, '\n');
		char line[256];
		u32 len = eol ? (u32)(eol - at) : (u32)strlen(at);
		char target[64];

		if (len >= sizeof(line)) {
			len = sizeof(line) - 1;
		}

		memcpy(line, at, len);
		line[len] = '\0';

		if (sscanf(line, "version %32s", version) == 1) {
			// nothing else to do
		} else if (sscanf(line, "commit %16s", commit) == 1) {
			// nor here
		} else if (!found && sscanf(line, "build %63s %63s %64s %lu", target, asset, sha, &size) == 4) {
			// Only the line for this build is kept, and the rest of the
			// manifest is still read: version and commit are as likely to be
			// written after the builds as before, and stopping at the first
			// match would leave a release describing itself as nameless.
			found = strcmp(target, VERSION_TARGET) == 0;
		}

		if (!eol) {
			break;
		}

		at = eol + 1;
	}

	if (version[0] == '\0' || commit[0] == '\0') {
		snprintf(err, errsize, "%s", LANG_N("the release did not say which version it is"));
		return false;
	}

	if (!found) {
		snprintf(err, errsize, "the latest release has no build for " VERSION_TARGET);
		return false;
	}

	if (strlen(sha) != 64 || size == 0 || size > UPDATE_MAXBYTES) {
		snprintf(err, errsize, "%s", LANG_N("the release described a file this cannot be"));
		return false;
	}

	memset(out, 0, sizeof(*out));
	snprintf(out->version, sizeof(out->version), "%s", version);
	snprintf(out->commit, sizeof(out->commit), "%s", commit);
	snprintf(out->asset, sizeof(out->asset), "%s", asset);
	snprintf(out->sha, sizeof(out->sha), "%s", sha);
	out->size = (u32)size;

	return true;
}

/**
 * The release this build follows, as a URL to fetch files out of.
 */
static const char *updateBaseUrl(void)
{
	if (g_UpdateUrl[0]) {
		return g_UpdateUrl;
	}

	return strcmp(VERSION_CHANNEL, "stable") == 0 ? UPDATE_URL_STABLE : UPDATE_URL_DEV;
}

const char *updateOtherChannel(void)
{
	return strcmp(VERSION_CHANNEL, "stable") == 0 ? "dev" : "stable";
}

/**
 * Where the other channel's releases are. With Mod.UpdateServer set, a folder
 * named after the channel under it - "<server>/stable" or "<server>/dev" -
 * so one test server can play both channels; with it unset, GitHub's.
 */
static const char *updateOtherBaseUrl(void)
{
	static char url[300];

	if (g_UpdateUrl[0]) {
		snprintf(url, sizeof(url), "%s/%s", g_UpdateUrl, updateOtherChannel());
		return url;
	}

	return strcmp(updateOtherChannel(), "stable") == 0 ? UPDATE_URL_STABLE : UPDATE_URL_DEV;
}

/**
 * The newest entry in a copy of patchnotes.txt, and its date.
 *
 * Both channels are built from the same branch and number their notes from the
 * same file, so this is the one measure of "older" and "newer" that works
 * across them: a dev build's short hash says nothing about whether a stable
 * tag came before or after it, but notes 200 came before notes 210 whichever
 * channel carries them.
 */
static void updateNewestNotes(const char *text, s32 *num, char *date, u32 datesize)
{
	const char *at = text;

	*num = 0;
	date[0] = '\0';

	while (at && *at) {
		const char *eol = strchr(at, '\n');
		char word[16] = { 0 };
		int value;

		if (strncmp(at, "notes ", 6) == 0 && sscanf(at, "notes %d %15s", &value, word) >= 1 && value > *num) {
			*num = value;
			snprintf(date, datesize, "%s", (word[0] >= '0' && word[0] <= '9') ? word : "");
		}

		at = eol ? eol + 1 : NULL;
	}
}

static bool updateFetchManifestFrom(const char *base, struct updaterel *out, char *err, u32 errsize);

/**
 * The other channel's manifest and the newest number in its notes. Failure is
 * only a line on the page ("not found"), never the check's result.
 */
static void updateFetchOther(void)
{
	struct updaterel rel;
	char err[160] = { 0 };
	bool ok = updateFetchManifestFrom(updateOtherBaseUrl(), &rel, err, sizeof(err));

	if (ok) {
		struct ghostnetbuf buf = { NULL, 0, NULL, 0 };
		struct ghostnetreq req;
		char url[512];
		s32 status = 0;
		char nerr[160] = { 0 };

		snprintf(url, sizeof(url), "%s/%s", updateOtherBaseUrl(), UPDATE_NOTES);
		memset(&req, 0, sizeof(req));
		req.url = url;
		req.redirect = true;
		req.cancel = &g_Cancel;
		buf.maxlen = UPDATE_NOTESMAXBYTES;

		if (ghostnetSend(&req, &buf, &status, nerr, sizeof(nerr)) && status == 200 && buf.data) {
			updateNewestNotes(buf.data, &rel.notesnum, rel.notesdate, sizeof(rel.notesdate));
		}

		free(buf.data);
		sysLogPrintf(LOG_NOTE, "update: %s channel has %s (%s), notes %d", updateOtherChannel(),
				rel.version, rel.commit, rel.notesnum);
	} else {
		sysLogPrintf(LOG_NOTE, "update: %s channel not found (%s)", updateOtherChannel(), err);
	}

	SDL_LockMutex(g_Lock);
	g_OtherKnown = ok;
	g_OtherAsked = true;

	if (ok) {
		g_Other = rel;
	}

	SDL_UnlockMutex(g_Lock);
}

static bool updateFetchManifest(char *err, u32 errsize)
{
	struct updaterel rel;

	if (!updateFetchManifestFrom(updateBaseUrl(), &rel, err, errsize)) {
		return false;
	}

	SDL_LockMutex(g_Lock);
	snprintf(g_Version, sizeof(g_Version), "%s", rel.version);
	snprintf(g_Commit, sizeof(g_Commit), "%s", rel.commit);
	snprintf(g_Asset, sizeof(g_Asset), "%s", rel.asset);
	snprintf(g_Sha, sizeof(g_Sha), "%s", rel.sha);
	g_Size = rel.size;
	SDL_UnlockMutex(g_Lock);

	return true;
}

static bool updateFetchManifestFrom(const char *base, struct updaterel *out, char *err, u32 errsize)
{
	struct ghostnetbuf buf = { NULL, 0, NULL };
	struct ghostnetreq req;
	char url[512];
	s32 status = 0;
	bool ok;

	snprintf(url, sizeof(url), "%s/%s", base, UPDATE_MANIFEST);

	memset(&req, 0, sizeof(req));
	req.url = url;
	req.redirect = true;
	req.cancel = &g_Cancel;

	if (!ghostnetSend(&req, &buf, &status, err, errsize)) {
		free(buf.data);
		return false;
	}

	if (status != 200 || buf.len == 0) {
		// 404 is the ordinary answer from a repository that has tags but no
		// release carrying a manifest yet, which is a thing to say plainly
		// rather than an error to blame the network for.
		snprintf(err, errsize, status == 404
				? "there is no release to update to yet"
				: "the update server answered %d", status);
		free(buf.data);
		return false;
	}

	ok = updateParseManifest(buf.data, out, err, errsize);
	free(buf.data);

	return ok;
}

static void updateSetNotes(char *notes)
{
	s32 num = 0;
	char date[16] = { 0 };

	if (notes) {
		updateNewestNotes(notes, &num, date, sizeof(date));
	}

	SDL_LockMutex(g_Lock);
	free(g_Notes);
	g_Notes = notes;
	g_NotesNum = num;
	snprintf(g_NotesDate, sizeof(g_NotesDate), "%s", date);
	g_NotesGeneration++;
	SDL_UnlockMutex(g_Lock);
}

/**
 * Fetch the release's patch notes, after its manifest and on the same budget.
 *
 * Every failure here is quiet on purpose. The check has already answered the
 * question the player asked - is there a newer build - and a release that
 * predates the notes, or a notes file that did not come through, changes
 * nothing about that answer. The log says what happened, for whoever wonders
 * why the page has nothing new on it.
 */
static void updateFetchNotes(void)
{
	struct ghostnetbuf buf = { NULL, 0, NULL, 0 };
	struct ghostnetreq req;
	char url[512];
	char err[160] = { 0 };
	s32 status = 0;

	snprintf(url, sizeof(url), "%s/%s", updateBaseUrl(), UPDATE_NOTES);

	memset(&req, 0, sizeof(req));
	req.url = url;
	req.redirect = true;
	req.cancel = &g_Cancel;
	buf.maxlen = UPDATE_NOTESMAXBYTES;

	if (!ghostnetSend(&req, &buf, &status, err, sizeof(err))) {
		// err normally says why already
		if (err[0] == '\0') {
			snprintf(err, sizeof(err), "%s", LANG_N("the request failed"));
		}
	} else if (status == 404) {
		snprintf(err, sizeof(err), "%s", LANG_N("the release has none"));
	} else if (status != 200) {
		snprintf(err, sizeof(err), "the server answered %d", status);
	} else if (buf.len == 0) {
		snprintf(err, sizeof(err), "%s", LANG_N("the file was empty"));
	}

	if (err[0]) {
		sysLogPrintf(LOG_NOTE, "update: no patch notes (%s)", err);
		free(buf.data);
		updateSetNotes(NULL);
		return;
	}

	// The transport terminates what it hands back, the way the manifest
	// parser relies on; the notes are parsed the same way.
	sysLogPrintf(LOG_NOTE, "update: patch notes, %u bytes", (u32)buf.len);
	updateSetNotes(buf.data);
}

/**
 * The fetched patch notes, as a copy the caller frees, or NULL when there are
 * none. A copy because the worker may replace them while the menu reads them.
 */
char *updateCopyNotes(void)
{
	char *copy = NULL;

	SDL_LockMutex(g_Lock);

	if (g_Notes) {
		copy = strdup(g_Notes);
	}

	SDL_UnlockMutex(g_Lock);

	return copy;
}

u32 updateGetNotesGeneration(void)
{
	u32 generation;

	SDL_LockMutex(g_Lock);
	generation = g_NotesGeneration;
	SDL_UnlockMutex(g_Lock);

	return generation;
}

/**
 * Whether the release the manifest describes is a different build from this
 * one.
 *
 * The commit rather than the version, because the version is a tag and this
 * build may not have been cut from a tag at all - anything built from a branch
 * checkout has a hash and no version. Two builds of the same commit are the
 * same program whatever they were called at the time.
 */
static bool updateIsNewer(void)
{
	u32 mine = (u32)strlen(VERSION_HASH);
	u32 theirs;
	bool differs;

	SDL_LockMutex(g_Lock);
	theirs = (u32)strlen(g_Commit);
	// Whichever is shorter decides how much is compared, because the two ends
	// do not agree on how long a short hash is. `git rev-parse --short` picks
	// its own length out of how many objects the repository has, so the CI
	// runner's fresh clone says 2969ab9 where a working copy that has been
	// fetched into for weeks says 2969ab9a2. They are the same commit, and a
	// straight strcmp told anyone building locally that they were a release
	// behind themselves.
	//
	// A prefix match cannot say one is newer than the other and is not asked
	// to: what it answers is whether the release is a different build, and the
	// only release ever offered is the latest one on this build's channel.
	differs = g_Force || strncmp(g_Commit, VERSION_HASH, mine < theirs ? mine : theirs) != 0;
	SDL_UnlockMutex(g_Lock);

	return differs;
}

/**
 * Arm a re-download of the release this build already is.
 *
 * Testing the updater otherwise means pushing a commit for the release job to
 * build, waiting for it, and doing that again for the next thing worth trying
 * - which is a repository history made of things that were not worth
 * committing. This says "want it anyway" instead.
 *
 * It arms rather than downloads: the check still has to succeed and the
 * manifest still has to describe a build for this platform, so what is
 * exercised is the whole path rather than a shortcut into the middle of it.
 */
void updateForceRedownload(void)
{
	SDL_LockMutex(g_Lock);
	g_Force = true;
	SDL_UnlockMutex(g_Lock);
}

bool updateIsForced(void)
{
	bool forced;

	SDL_LockMutex(g_Lock);
	forced = g_Force;
	SDL_UnlockMutex(g_Lock);

	return forced;
}

/**
 * Fetch the new build, check it, and put it where this one is.
 *
 * The order matters and is the whole of the care here. Everything that can
 * fail happens to a file with another name: the download, the size check, the
 * hash. Only once the file on disk is known to be the file the release
 * describes does anything move, and the move is two renames rather than a
 * write over the top - because the file being replaced is the program doing
 * the replacing, which on Windows cannot be written to at all and on Linux
 * cannot be written to safely.
 *
 * If the second rename fails the first is undone, because a machine with
 * neither an old game nor a new one is the one outcome worth going out of the
 * way to avoid.
 */
static bool updateDownload(bool other, char *msg, u32 msgsize)
{
	struct ghostnetbuf *buf = &g_Download;
	struct ghostnetreq req;
	char url[512];
	char newpath[FS_MAXPATH];
	char oldpath[FS_MAXPATH];
	char curpath[FS_MAXPATH];
	char sha[65];
	char asset[64];
	char want[65];
	u32 size;
	s32 status = 0;
	FILE *f;

	SDL_LockMutex(g_Lock);

	if (other) {
		snprintf(asset, sizeof(asset), "%s", g_OtherKnown ? g_Other.asset : "");
		snprintf(want, sizeof(want), "%s", g_Other.sha);
		size = g_Other.size;
	} else {
		snprintf(asset, sizeof(asset), "%s", g_Asset);
		snprintf(want, sizeof(want), "%s", g_Sha);
		size = g_Size;
	}

	g_DownloadTotal = size;
	SDL_UnlockMutex(g_Lock);

	if (asset[0] == '\0') {
		snprintf(msg, msgsize, "%s", LANG_N("check for an update first"));
		return false;
	}

	updatePath(".new", newpath, sizeof(newpath));
	// A channel switch keeps the build it replaces as .prev, which nothing
	// removes: the way back is to put that file where the game is. An
	// ordinary update's .old goes at the next start, as it always has.
	updatePath(other ? ".prev" : ".old", oldpath, sizeof(oldpath));
	updatePath(NULL, curpath, sizeof(curpath));

	f = fopen(newpath, "wb");

	if (f == NULL) {
		snprintf(msg, msgsize, "cannot write %s (%s)", newpath, strerror(errno));
		return false;
	}

	snprintf(url, sizeof(url), "%s/%s", other ? updateOtherBaseUrl() : updateBaseUrl(), asset);

	memset(&req, 0, sizeof(req));
	req.url = url;
	req.redirect = true;
	req.timeout = UPDATE_DOWNLOADTIMEOUT;
	req.cancel = &g_Cancel;
	buf->data = NULL;
	buf->len = 0;
	buf->sink = f;
	// The manifest said how big the file is. Anything past that is not the
	// file, and is refused as it arrives rather than written to disk first.
	buf->maxlen = size;

	if (!ghostnetSend(&req, buf, &status, msg, msgsize)) {
		fclose(f);
		remove(newpath);
		return false;
	}

	fclose(f);

	if (status != 200) {
		snprintf(msg, msgsize, "the download answered %d", status);
		remove(newpath);
		return false;
	}

	if (buf->len != size) {
		snprintf(msg, msgsize, "the download stopped early (%u of %u bytes)", (u32)buf->len, size);
		remove(newpath);
		return false;
	}

	if (!sha256File(newpath, sha)) {
		snprintf(msg, msgsize, "%s", LANG_N("could not read back what was downloaded"));
		remove(newpath);
		return false;
	}

	if (strcmp(sha, want) != 0) {
		snprintf(msg, msgsize, "%s", LANG_N("the download is not the file the release describes"));
		remove(newpath);
		return false;
	}

#ifndef PLATFORM_WIN32
	// The package the release job builds carries the executable bit; a file
	// this wrote itself does not, and a copy of the game nothing can start is
	// the same as no copy at all.
	if (chmod(newpath, 0755) != 0) {
		snprintf(msg, msgsize, "%s", LANG_N("could not make the new build executable"));
		remove(newpath);
		return false;
	}
#endif

	remove(oldpath);

	if (rename(curpath, oldpath) != 0) {
		// The path is in the message because the only way this fails is that
		// the path is not the file it was meant to be, and a player cannot act
		// on being told that something did not work.
		snprintf(msg, msgsize, "could not move %s aside (%s)", curpath, strerror(errno));
		remove(newpath);
		return false;
	}

	if (rename(newpath, curpath) != 0) {
		// Put back what was moved. This is the only path here that can leave
		// the install worse than it found it, so it is the only one that
		// tidies up after itself rather than reporting and stopping.
		rename(oldpath, curpath);
		snprintf(msg, msgsize, "%s", LANG_N("could not put the new build in place"));
		remove(newpath);
		return false;
	}

	// The marker for the next start, written against curpath rather than
	// asking where this process is running from: by now that is the file that
	// was moved aside.
	{
		char marker[FS_MAXPATH];
		FILE *m;

		snprintf(marker, sizeof(marker), "%s.updated", curpath);

		m = fopen(marker, "wb");

		if (m) {
			SDL_LockMutex(g_Lock);
			fprintf(m, "%s\n", other ? g_Other.version : g_Version);
			SDL_UnlockMutex(g_Lock);
			fclose(m);
		}
	}

	SDL_LockMutex(g_Lock);
	g_Staged = true;
	g_Force = false;
	snprintf(g_StagedPath, sizeof(g_StagedPath), "%s", curpath);
	SDL_UnlockMutex(g_Lock);

	return true;
}

/**
 * UPDATE_JOB_AUTO's second half, on the worker: put the build the check found
 * in place. False leaves the page and the notice offering it by hand.
 */
static bool updateAutoDownload(void)
{
	char msg[160] = { 0 };
	bool go;

	SDL_LockMutex(g_Lock);
	go = !g_Cancel && !g_Force && strcmp(g_Version, g_AutoSkip) != 0;

	if (go) {
		// From here there are files on the way, so updateShutdown() has to wait
		// for this (briefly: g_Cancel ends the transfer) and not leave it to
		// die with the process. It raises g_Cancel before it takes the lock.
		g_Quiet = false;
	}

	SDL_UnlockMutex(g_Lock);

	if (!go) {
		return false;
	}

	if (!updateDownload(false, msg, sizeof(msg))) {
		sysLogPrintf(LOG_NOTE, "update: the automatic update failed (%s)", msg);
		return false;
	}

	SDL_LockMutex(g_Lock);
	g_StagedQuietly = true;
	sysLogPrintf(LOG_NOTE, "update: %s is in place for the next start", g_Version);
	SDL_UnlockMutex(g_Lock);

	updateSetResult(UPDATE_STAGED, "Installed. Restart to start using it.");

	return true;
}

static int updateWorker(void *arg)
{
	char msg[160] = { 0 };
	bool quiet;
	s32 job;

	SDL_LockMutex(g_Lock);
	job = g_Job;
	SDL_UnlockMutex(g_Lock);

	if (job == UPDATE_JOB_CHECK || job == UPDATE_JOB_AUTO) {
		bool fetched = updateFetchManifest(msg, sizeof(msg));

		// Only once there is a release to describe. The notes are fetched
		// before the result is published, so the page never shows "is out"
		// with an empty notes row that fills in a moment later.
		if (fetched) {
			updateFetchNotes();
		}

		SDL_LockMutex(g_Lock);
		quiet = g_Quiet;
		SDL_UnlockMutex(g_Lock);

		// The other channel only for a player on the page: the startup check
		// has no use for it and makes as few requests as it can.
		if (!quiet) {
			updateFetchOther();
		}

		if (!fetched) {
			SDL_LockMutex(g_Lock);
			quiet = g_Quiet;
			SDL_UnlockMutex(g_Lock);

			if (quiet) {
				sysLogPrintf(LOG_NOTE, "update: background check found nothing (%s)", msg);
				updateSetResult(UPDATE_IDLE, "");
			} else {
				updateSetResult(UPDATE_ERROR, msg);
			}
		} else if (updateIsNewer()) {
			SDL_LockMutex(g_Lock);

			if (g_Force) {
				snprintf(msg, sizeof(msg), "Ready to install %s again.", g_Version);
			} else {
				snprintf(msg, sizeof(msg), "%s is out. You have %s.", g_Version, VERSION_HASH);
			}

			SDL_UnlockMutex(g_Lock);

			if (job != UPDATE_JOB_AUTO || !updateAutoDownload()) {
				updateSetResult(UPDATE_FOUND, msg);
			}
		} else {
			updateSetResult(UPDATE_CURRENT, strcmp(VERSION_CHANNEL, "stable") == 0
					? "This is the latest release."
					: "This is the latest dev build.");
		}
	} else if (job == UPDATE_JOB_SWITCH) {
		if (updateDownload(true, msg, sizeof(msg))) {
			SDL_LockMutex(g_Lock);
			snprintf(msg, sizeof(msg), "Switched to %s (%s).\nRestart to start using it.",
					updateOtherChannel(), g_Other.version);
			SDL_UnlockMutex(g_Lock);
			sysLogPrintf(LOG_NOTE, "update: switched to %s", updateOtherChannel());
			updateSetResult(UPDATE_STAGED, msg);
		} else {
			updateSetResult(UPDATE_ERROR, msg);
		}
	} else if (job == UPDATE_JOB_INSTALL) {
		if (updateDownload(false, msg, sizeof(msg))) {
			updateSetResult(UPDATE_STAGED, "Installed. Restart to start using it.");
		} else {
			updateSetResult(UPDATE_ERROR, msg);
		}
	}

	SDL_LockMutex(g_Lock);
	g_Job = UPDATE_JOB_NONE;
	g_Quiet = false;
	SDL_UnlockMutex(g_Lock);

	return 0;
}

static void updateStart(s32 job)
{
	if (!updateIsAvailable() || updateGetState() == UPDATE_BUSY) {
		return;
	}

	if (g_Thread) {
		SDL_WaitThread(g_Thread, NULL);
		g_Thread = NULL;
	}

	SDL_LockMutex(g_Lock);
	g_Job = job;
	g_State = UPDATE_BUSY;
	snprintf(g_Message, sizeof(g_Message), "%s",
			job != UPDATE_JOB_CHECK && job != UPDATE_JOB_AUTO ? LANG_N("Downloading...") : LANG_N("Asking GitHub..."));
	SDL_UnlockMutex(g_Lock);

	g_Thread = SDL_CreateThread(updateWorker, "pdupdate", NULL);

	if (g_Thread == NULL) {
		updateSetResult(UPDATE_ERROR, "could not start the update");
		SDL_LockMutex(g_Lock);
		g_Job = UPDATE_JOB_NONE;
		SDL_UnlockMutex(g_Lock);
	}
}

void updateCheck(void)
{
	updateStart(UPDATE_JOB_CHECK);
}

/**
 * The same check, started by the update notice rather than by a player.
 *
 * Only ever from idle, so it can never take over a check or a download the
 * player started. The flag is raised before the worker exists, so the worker
 * sees it from its first line.
 */
static void updateStartQuietly(s32 job)
{
	if (!updateIsAvailable() || updateGetState() != UPDATE_IDLE) {
		return;
	}

	SDL_LockMutex(g_Lock);
	g_Quiet = true;
	SDL_UnlockMutex(g_Lock);

	updateStart(job);

	if (g_Thread == NULL) {
		SDL_LockMutex(g_Lock);
		g_Quiet = false;
		SDL_UnlockMutex(g_Lock);
	}
}

void updateCheckInBackground(void)
{
	updateStartQuietly(UPDATE_JOB_CHECK);
}

void updateInstallInBackground(const char *skip)
{
	// only ever from idle, so no worker is reading it
	if (updateGetState() == UPDATE_IDLE) {
		snprintf(g_AutoSkip, sizeof(g_AutoSkip), "%s", skip);
		updateStartQuietly(UPDATE_JOB_AUTO);
	}
}

bool updateIsStagedQuietly(void)
{
	bool quietly;

	SDL_LockMutex(g_Lock);
	quietly = g_Staged && g_StagedQuietly;
	SDL_UnlockMutex(g_Lock);

	return quietly;
}

void updateRequestRelaunch(void)
{
	SDL_LockMutex(g_Lock);
	g_StagedQuietly = false;
	SDL_UnlockMutex(g_Lock);
}

const char *updateGetCommit(void)
{
	static char copy[sizeof(g_Commit)];

	SDL_LockMutex(g_Lock);
	snprintf(copy, sizeof(copy), "%s", g_Commit);
	SDL_UnlockMutex(g_Lock);

	return copy;
}

/**
 * Put the other channel's latest build in place of this one. The page's
 * confirm dialog has already backed up the saves (updateBackupSaves()).
 */
void updateSwitchChannel(void)
{
	s32 state = updateGetState();

	if (state == UPDATE_BUSY || state == UPDATE_STAGED || !updateGetOther(NULL)) {
		return;
	}

	updateStart(UPDATE_JOB_SWITCH);
}

bool updateGetOther(struct updaterel *out)
{
	bool known;

	SDL_LockMutex(g_Lock);
	known = g_OtherKnown;

	if (known && out) {
		*out = g_Other;
	}

	SDL_UnlockMutex(g_Lock);

	return known;
}

bool updateOtherWasAsked(void)
{
	bool asked;

	SDL_LockMutex(g_Lock);
	asked = g_OtherAsked;
	SDL_UnlockMutex(g_Lock);

	return asked;
}

void updateGetNotesNewest(s32 *num, char *date, u32 datesize)
{
	SDL_LockMutex(g_Lock);
	*num = g_NotesNum;
	snprintf(date, datesize, "%s", g_NotesDate);
	SDL_UnlockMutex(g_Lock);
}

/**
 * Whether a file at the top of the save folder is one a switch backs up.
 *
 * The settings and the saves, by name: pd.ini, the eeprom, the combat
 * simulator setups, GE Plus's best times, and any other .ini or .bin the game
 * keeps there - but not the Vulkan pipeline caches, which are rebuilt, and not
 * the executables that share the folder.
 */
static bool updateIsSaveFile(const char *name)
{
	const char *dot = strrchr(name, '.');

	if (strcmp(name, "geplus-times.txt") == 0 || strcmp(name, "modconfig.txt") == 0) {
		return true;
	}

	if (dot == NULL || strncmp(name, "vulkan-", 7) == 0) {
		return false;
	}

	return strcmp(dot, ".ini") == 0 || strcmp(dot, ".bin") == 0;
}

struct updatebackup {
	char from[FS_MAXPATH];
	char to[FS_MAXPATH];
	s32 copied;
	bool failed;
};

static void updateBackupOne(const char *name, void *arg)
{
	struct updatebackup *b = arg;
	char src[FS_MAXPATH];
	char dst[FS_MAXPATH];
	struct stat st;
	FILE *in;
	FILE *out;
	char chunk[16384];
	size_t got;

	if (!updateIsSaveFile(name)) {
		return;
	}

	snprintf(src, sizeof(src), "%s/%s", b->from, name);
	snprintf(dst, sizeof(dst), "%s/%s", b->to, name);

	// Files only, and nothing the size of something that is not a save.
	if (stat(src, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > 16 * 1024 * 1024) {
		return;
	}

	in = fopen(src, "rb");

	if (in == NULL) {
		b->failed = true;
		return;
	}

	out = fopen(dst, "wb");

	if (out == NULL) {
		fclose(in);
		b->failed = true;
		return;
	}

	while ((got = fread(chunk, 1, sizeof(chunk), in)) > 0) {
		if (fwrite(chunk, 1, got, out) != got) {
			b->failed = true;
			break;
		}
	}

	fclose(in);

	if (fclose(out) != 0) {
		b->failed = true;
	}

	b->copied++;
}

/**
 * Copy pd.ini and the saves into backups/<date>-<time>/ in the save folder,
 * with a FROM.txt naming the build, before a channel switch.
 *
 * A switch can go backwards - dev to a stable release cut weeks earlier - and
 * an older build drops every pd.ini key it does not know when it loads and
 * writes the file back without them, and may not read a save a newer build
 * wrote. The copy is how a player who switches back gets their settings back.
 * pd.ini is written first so the copy is of what the player has now. On the
 * main thread, before the download starts: nothing else writes these files
 * while this runs. outdir gets the folder, as a path the page can show.
 */
bool updateBackupSaves(char *outdir, u32 outsize)
{
	struct updatebackup b;
	char stamp[64];
	char base[FS_MAXPATH];
	time_t now = time(NULL);
	struct tm *tm = localtime(&now);

	configSave(CONFIG_PATH);

	memset(&b, 0, sizeof(b));
	snprintf(b.from, sizeof(b.from), "%s", fsFullPath("$S"));

	if (tm) {
		strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", tm);
	} else {
		snprintf(stamp, sizeof(stamp), "%ld", (long)now);
	}

	snprintf(base, sizeof(base), "%s/backups", b.from);
	fsCreateDir("$S/backups");
	snprintf(b.to, sizeof(b.to), "%s/%s", base, stamp);

	{
		char rel[FS_MAXPATH];
		FILE *f;

		snprintf(rel, sizeof(rel), "$S/backups/%s", stamp);

		if (fsCreateDir(rel) != 0) {
			sysLogPrintf(LOG_ERROR, "update: could not make %s", b.to);
			snprintf(outdir, outsize, "backups/%s", stamp);
			return false;
		}

		snprintf(outdir, outsize, "backups/%s", stamp);

		// Which build these came from, for whoever opens the folder later.
		snprintf(rel, sizeof(rel), "%s/FROM.txt", b.to);
		f = fopen(rel, "wb");

		if (f) {
			fprintf(f, "Saved by %s %s (%s channel) before switching to %s.\n"
					"To go back: copy these files over the ones in the save folder.\n",
					VERSION_BRANCH, VERSION_HASH, VERSION_CHANNEL, updateOtherChannel());
			fclose(f);
		}
	}

	fsScanDir("$S", updateBackupOne, &b);

	sysLogPrintf(b.failed ? LOG_ERROR : LOG_NOTE, "update: backed up %d files to %s%s",
			b.copied, b.to, b.failed ? " (some failed)" : "");

	return !b.failed && b.copied > 0;
}

void updateInstall(void)
{
	if (updateGetState() == UPDATE_FOUND) {
		updateStart(UPDATE_JOB_INSTALL);
	}
}

bool updateIsAvailable(void)
{
#ifdef PD_GHOST_NET
	return true;
#else
	return false;
#endif
}

s32 updateGetState(void)
{
	s32 state;

	SDL_LockMutex(g_Lock);
	state = g_State;
	SDL_UnlockMutex(g_Lock);

	return state;
}

/**
 * The result and the release name, copied out from under the lock.
 *
 * The worker writes both, and returning the buffers themselves handed the menu
 * a string that could change halfway through being drawn. The copies are
 * per-call statics, which is safe for the one caller there is: the menu, on
 * the main thread, once a frame.
 */
const char *updateGetMessage(void)
{
	static char copy[sizeof(g_Message)];

	if (!updateIsAvailable()) {
		return LANG_N("this build has no network support");
	}

	SDL_LockMutex(g_Lock);
	snprintf(copy, sizeof(copy), "%s", g_Message);
	SDL_UnlockMutex(g_Lock);

	return copy;
}

const char *updateGetVersion(void)
{
	static char copy[sizeof(g_Version)];

	SDL_LockMutex(g_Lock);
	snprintf(copy, sizeof(copy), "%s", g_Version);
	SDL_UnlockMutex(g_Lock);

	return copy;
}

/**
 * How much of the new build has arrived, in bytes, and how much there is.
 *
 * Zero for the total until a check has found something, which is also how the
 * menu knows there is nothing to say yet.
 */
void updateGetProgress(u32 *done, u32 *total)
{
	SDL_LockMutex(g_Lock);
	*total = g_DownloadTotal ? g_DownloadTotal : g_Size;
	SDL_UnlockMutex(g_Lock);

	*done = (u32)g_Download.len;
}

bool updateIsStaged(void)
{
	bool staged;

	SDL_LockMutex(g_Lock);
	staged = g_Staged;
	SDL_UnlockMutex(g_Lock);

	return staged;
}

/**
 * Remove the build that was moved aside, if there is one.
 *
 * At startup rather than when it was moved, because on Windows the file being
 * moved aside is the running program and nothing can delete it until it is not
 * running any more. Failure is ignored on purpose: a leftover file next to the
 * game is untidy and nothing else, and there is no point telling a player
 * about it on the way into a menu they did not ask for.
 */
bool updateWasJustInstalled(void)
{
	return g_JustInstalled;
}

void updateCleanUp(void)
{
	char oldpath[FS_MAXPATH];

	// The marker the install left, if this is the first start after one. Read
	// and removed in the same breath, so a second start is an ordinary start.
	updatePath(".updated", oldpath, sizeof(oldpath));

	if (fsFileSize(oldpath) >= 0) {
		g_JustInstalled = true;
		remove(oldpath);
	}

	updatePath(".old", oldpath, sizeof(oldpath));
	remove(oldpath);

	// A .new left behind is a download that was interrupted between being
	// written and being checked. It is dead weight and never a build anything
	// would start.
	updatePath(".new", oldpath, sizeof(oldpath));
	remove(oldpath);
}

/**
 * Hand over to the build that was downloaded.
 *
 * Called after the game has shut down, so what starts is not sharing a window,
 * an audio device or a save file with what it replaces. The arguments are this
 * process's own, so a player who started the game with --savedir or a mod list
 * gets the same game back.
 *
 * POSIX replaces this process and never returns. Windows has no such call, so
 * the new copy is started alongside and this one falls off the end of main()
 * immediately afterwards.
 */
#ifdef PLATFORM_WIN32
/**
 * One argument, quoted so the C runtime's command line parser gives it back
 * whole. Arguments that need no quoting are returned as they are. The result
 * is for a process that is about to exec and is never freed.
 */
static const char *updateQuoteArg(const char *arg)
{
	size_t len = strlen(arg);
	size_t slashes = 0;
	size_t i;
	char *out;
	char *p;

	if (len > 0 && strpbrk(arg, " \t\"") == NULL) {
		return arg;
	}

	// Worst case is every character a backslash that has to be doubled,
	// plus the quotes and the terminator.
	out = malloc(len * 2 + 3);

	if (out == NULL) {
		return arg;
	}

	p = out;
	*p++ = '"';

	for (i = 0; i < len; i++) {
		if (arg[i] == '\\') {
			slashes++;
			continue;
		}

		if (arg[i] == '"') {
			// Backslashes before a quote are doubled, then the quote is
			// escaped.
			memset(p, '\\', slashes * 2 + 1);
			p += slashes * 2 + 1;
			slashes = 0;
			*p++ = '"';
			continue;
		}

		memset(p, '\\', slashes);
		p += slashes;
		slashes = 0;
		*p++ = arg[i];
	}

	// Trailing backslashes precede the closing quote, so they double too.
	memset(p, '\\', slashes * 2);
	p += slashes * 2;
	*p++ = '"';
	*p = '\0';

	return out;
}
#endif

/**
 * Start `path` and let this process end. Never returns on POSIX.
 */
static void updateExec(const char *path)
{
	sysLogPrintf(LOG_NOTE, "update: starting %s", path);

	// exec does not flush what stdout is holding, and on the path that works
	// there is no later chance to. The one line worth having in the log when
	// somebody asks why the game came back different is this one.
	fflush(NULL);

#ifdef PLATFORM_WIN32
	{
		// The spawn family builds the child's command line by joining the
		// strings with spaces and nothing else, so an argument with a space
		// in it - a save directory under a name like John Smith - arrives as
		// two. Each one is quoted the way the C runtime on the other side
		// takes them apart: quotes around the whole, a backslash before
		// each quote, and backslashes doubled only where they precede one.
		const char **argv = sysGetArgv();
		s32 argc = 0;
		const char **quoted;
		s32 i;

		while (argv[argc]) {
			argc++;
		}

		quoted = calloc(argc + 1, sizeof(char *));

		for (i = 0; quoted && i < argc; i++) {
			quoted[i] = updateQuoteArg(argv[i]);
		}

		_spawnv(_P_NOWAIT, path, quoted ? quoted : argv);
	}
#else
	execv(path, (char *const *)sysGetArgv());
	// Only reached if the new build could not be started at all, which leaves
	// the player looking at a game that quit. Saying so in the log is all
	// there is left to do from here.
	sysLogPrintf(LOG_ERROR, "update: could not start %s", path);
#endif
}

void updateRelaunchIfStaged(void)
{
	char path[FS_MAXPATH];

	// A restart the player asked for (the Mods page) comes here too when a
	// build is in place: updateRelaunchSelf() would find the one moved aside.
	if (!updateIsStaged() || (updateIsStagedQuietly() && !sysRestartRequested())) {
		return;
	}

	SDL_LockMutex(g_Lock);
	snprintf(path, sizeof(path), "%s", g_StagedPath);
	SDL_UnlockMutex(g_Lock);

	updateExec(path);
}

/**
 * Start this same build again, with the same arguments. Used by the Mods page,
 * where a new selection only takes hold on a fresh start - and by the same
 * route the updater takes out, so that everything is written first.
 */
void updateRelaunchSelf(void)
{
	char path[FS_MAXPATH];

	if (!updateSelfPath(path, sizeof(path))) {
		sysLogPrintf(LOG_ERROR, "update: could not work out what to restart");
		return;
	}

	updateExec(path);
}

void updateInit(void)
{
	if (g_Lock == NULL) {
		g_Lock = SDL_CreateMutex();
	}

	if (g_UpdateUrl[0] && strncmp(g_UpdateUrl, "http://127.0.0.1", 16) != 0
			&& strncmp(g_UpdateUrl, "http://localhost", 16) != 0) {
		sysLogPrintf(LOG_WARNING,
				"update: Mod.UpdateServer is %s - the game will replace itself with whatever that serves",
				g_UpdateUrl);
	}

	updateCleanUp();
}

void updateShutdown(void)
{
	// Anything still downloading stops at its next read and fails, which
	// removes the partial file. Anything past the download - the hash, the
	// two renames - is short and runs to the end, which is the part that
	// must not be interrupted.
	g_Cancel = true;

	if (g_Thread && g_Lock) {
		bool quiet;

		SDL_LockMutex(g_Lock);
		quiet = g_Quiet && g_Job != UPDATE_JOB_NONE;
		SDL_UnlockMutex(g_Lock);

		if (quiet) {
			// The startup check is still asking. It has nothing to write and
			// nothing to leave behind, and a request stuck connecting to a
			// network that is not there - WinHTTP gives the cancel flag no
			// look-in until the connect gives up, ten seconds later - is no
			// reason for quitting to hang. It is left to end with the process,
			// and so is the lock it holds on to.
			SDL_DetachThread(g_Thread);
			g_Thread = NULL;
			return;
		}
	}

	if (g_Thread) {
		SDL_WaitThread(g_Thread, NULL);
		g_Thread = NULL;
	}

	if (g_Lock) {
		SDL_DestroyMutex(g_Lock);
		g_Lock = NULL;
	}

	free(g_Notes);
	g_Notes = NULL;
}
