/* SPDX-License-Identifier: Apache-2.0 */
/* The server asks for local files by their index in the list it got. That index must always name
 * the same file, and the list must not lead out of what was copied. */
#include <stdio.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <winpr/crt.h>
#include <winpr/clipboard.h>
#include <winpr/shell.h>
#include <winpr/string.h>

#include <freerdp/client/client_cliprdr_file.h>

#define CHECK(condition)                                                  \
	do                                                                    \
	{                                                                     \
		if (!(condition))                                                 \
		{                                                                 \
			(void)fprintf(stderr, "%d: failed: %s\n", __LINE__, #condition); \
			goto fail;                                                    \
		}                                                                 \
	} while (0)

static char root[64];

static const char* at(const char* name)
{
	static char buffers[4][1024];
	static size_t next = 0;
	char* buffer = buffers[next++ % ARRAYSIZE(buffers)];
	(void)snprintf(buffer, sizeof(buffers[0]), "%s/%s", root, name);
	return buffer;
}

static BOOL create_file(const char* name)
{
	FILE* fp = fopen(at(name), "w");
	if (!fp)
		return FALSE;
	(void)fputs(name, fp);
	return fclose(fp) == 0;
}

static BOOL replace_file(const char* name, const char* text)
{
	(void)unlink(at(name));
	FILE* fp = fopen(at(name), "w");
	if (!fp)
		return FALSE;
	(void)fputs(text, fp);
	return fclose(fp) == 0;
}

/* Writes into the file itself, unlike replace_file. */
static BOOL change_file(const char* name, const char* text)
{
	FILE* fp = fopen(at(name), "w");
	if (!fp)
		return FALSE;
	(void)fputs(text, fp);
	return fclose(fp) == 0;
}

/* Whether this process has the file open. */
static BOOL is_open(const char* name)
{
	struct stat wanted = WINPR_C_ARRAY_INIT;
	if (stat(at(name), &wanted) != 0)
		return FALSE;
	for (int fd = 0; fd < 20000; fd++)
	{
		struct stat info = WINPR_C_ARRAY_INIT;
		if ((fstat(fd, &info) == 0) && (info.st_dev == wanted.st_dev) &&
		    (info.st_ino == wanted.st_ino))
			return TRUE;
	}
	return FALSE;
}

static char answer[64];
static BOOL answered;

static UINT contents_response(CliprdrClientContext* context,
                              const CLIPRDR_FILE_CONTENTS_RESPONSE* response)
{
	WINPR_UNUSED(context);
	(void)memset(answer, 0, sizeof(answer));
	answered = (response->common.msgFlags & CB_RESPONSE_OK) != 0;
	if (answered && (response->cbRequested < sizeof(answer)))
		memcpy(answer, response->requestedData, response->cbRequested);
	return CHANNEL_RC_OK;
}

/* What the server gets for a range of a file, or null when it is refused. */
static const char* read_file(CliprdrClientContext* cliprdr, UINT32 lockId, UINT32 index,
                             UINT32 offset, UINT32 length)
{
	const CLIPRDR_FILE_CONTENTS_REQUEST request = { .streamId = 1,
		                                            .listIndex = index,
		                                            .dwFlags = FILECONTENTS_RANGE,
		                                            .nPositionLow = offset,
		                                            .cbRequested = length,
		                                            .haveClipDataId = TRUE,
		                                            .clipDataId = lockId };
	answered = FALSE;
	if (cliprdr->ServerFileContentsRequest(cliprdr, &request) != CHANNEL_RC_OK)
		return nullptr;
	return answered ? answer : nullptr;
}

static CLIPRDR_LOCAL_FILES_ERROR last_error;
static char last_name[1024];

/* Lists files and checks that each index names the same file for the server and the client.
 * Returns the number of entries, 0 after a refusal and -1 for a wrong list. */
static int list_files(CliprdrFileContext* file, UINT32 lockId, const char* uris, size_t limit)
{
	int rc = -1;
	FILEDESCRIPTORW* files = nullptr;
	UINT32 count = 0;
	last_error = cliprdr_file_context_list_local_files(file, uris, strlen(uris), limit, 60000,
	                                                   &files, &count, last_name,
	                                                   sizeof(last_name));
	if (last_error != CLIPRDR_LOCAL_FILES_OK)
		return (files || (count > 0)) ? -1 : 0;
	CHECK(files && (count > 0));
	for (UINT32 x = 0; x < count; x++)
	{
		struct stat info = WINPR_C_ARRAY_INIT;
		char name[MAX_PATH * 4] = WINPR_C_ARRAY_INIT;
		CHECK(ConvertWCharNToUtf8(files[x].cFileName, ARRAYSIZE(files[x].cFileName), name,
		                          sizeof(name)) > 0);
		for (char* c = name; *c; c++)
			if (*c == '\\')
				*c = '/';
		const char* local = cliprdr_file_context_get_local_path(file, lockId, x);
		CHECK(local && (strlen(local) > strlen(name)));
		if (strcmp(local + strlen(local) - strlen(name), name) != 0)
		{
			(void)fprintf(stderr, "entry %u: %s is not %s\n", x, name, local);
			goto fail;
		}
		const UINT64 size = ((UINT64)files[x].nFileSizeHigh << 32) | files[x].nFileSizeLow;
		const UINT64 time = ((UINT64)files[x].ftLastWriteTime.dwHighDateTime << 32) |
		                    files[x].ftLastWriteTime.dwLowDateTime;
		CHECK(cliprdr_file_context_get_local_size(file, lockId, x) == size);
		if (stat(local, &info) != 0)
			continue; /* deleted since */
		const BOOL directory = S_ISDIR(info.st_mode);
		CHECK(files[x].dwFileAttributes ==
		      (DWORD)(directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL));
		CHECK(directory ? (size == 0) : (size == (UINT64)info.st_size));
		CHECK(time == ((UINT64)info.st_mtime + 11644473600ull) * 10000000ull);
	}
	CHECK(!cliprdr_file_context_get_local_path(file, lockId, count));
	rc = (int)count;
fail:
	free(files);
	return rc;
}

static int index_of(CliprdrFileContext* file, UINT32 lockId, const char* path)
{
	for (int x = 0;; x++)
	{
		const char* local = cliprdr_file_context_get_local_path(file, lockId, (size_t)x);
		if (!local)
			return -1;
		if (strcmp(local, path) == 0)
			return x;
	}
}

int TestClientClipboardFiles(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	int rc = -1;
	char uris[2048] = WINPR_C_ARRAY_INIT;
	char name[1024] = WINPR_C_ARRAY_INIT;
	char command[128] = WINPR_C_ARRAY_INIT;
	CliprdrClientContext cliprdr = WINPR_C_ARRAY_INIT;
	CliprdrFileContext* file = cliprdr_file_context_new(nullptr);

	(void)strncpy(root, "/tmp/TestClientClipboardFiles.XXXXXX", sizeof(root) - 1);
	CHECK(mkdtemp(root));
	CHECK(file);
	cliprdr.ClientFileContentsResponse = contents_response;
	CHECK(cliprdr_file_context_init(file, &cliprdr));

	/* First without open files, as for those beyond the limit. */
	cliprdr_file_context_set_local_file_holding(file, 0, 120000);

	CHECK(mkdir(at("folder"), 0700) == 0 && mkdir(at("folder/inner"), 0700) == 0);
	CHECK(mkdir(at("outside"), 0700) == 0 && mkdir(at("folder/empty"), 0700) == 0);
	CHECK(create_file("outside/secret") && create_file("folder/a") && create_file("folder/b"));
	CHECK(create_file("folder/inner/c"));
	/* Out of the folder, back into it, and to nothing. */
	CHECK(symlink(at("outside/secret"), at("folder/file link")) == 0);
	CHECK(symlink(at("outside"), at("folder/inner/folder link")) == 0);
	CHECK(symlink(at("folder"), at("folder/inner/loop")) == 0);
	CHECK(symlink(at("missing"), at("folder/dangling")) == 0);

	/* folder, a, b, inner, c, empty. macOS ends the URI of a folder with a slash. */
	(void)snprintf(uris, sizeof(uris), "file://%s/\r\n", at("folder"));
	CHECK(list_files(file, 0, uris, 0) == 6);

	/* A link the user copied itself stands for its target. */
	CHECK(symlink(at("outside"), at("chosen")) == 0);
	(void)snprintf(uris, sizeof(uris), "file://%s", at("chosen"));
	CHECK(list_files(file, 0, uris, 0) == 2);
	CHECK(strcmp(read_file(&cliprdr, 0, 1, 0, 50), "outside/secret") == 0);

	/* "%2520" is a literal "%20" in the name, not a space. */
	CHECK(create_file("Report%202026.pdf") && create_file("Report 2026.pdf"));
	(void)snprintf(uris, sizeof(uris), "file://%s", at("Report%25202026.pdf"));
	CHECK(list_files(file, 0, uris, 0) == 1);
	CHECK(strcmp(cliprdr_file_context_get_local_path(file, 0, 0), at("Report%202026.pdf")) == 0);
	CHECK(mkdir(at("100%25"), 0700) == 0 && create_file("100%25/50%25"));
	(void)snprintf(uris, sizeof(uris), "file://%s", at("100%2525"));
	CHECK(list_files(file, 0, uris, 0) == 2);
	CHECK(strcmp(cliprdr_file_context_get_local_path(file, 0, 1), at("100%25/50%25")) == 0);
	CHECK(cliprdr_file_context_update_client_data(file, uris, strlen(uris)));
	CHECK(strcmp(cliprdr_file_context_get_local_path(file, 0, 1), at("100%25/50%25")) == 0);

	/* While the server reads, the same URI list means the same files, whatever happens to the
	 * folder. Once it is done, a paste gets the folder as it is then. */
	const CLIPRDR_LOCK_CLIPBOARD_DATA first = { .clipDataId = 5 };
	const CLIPRDR_LOCK_CLIPBOARD_DATA second = { .clipDataId = 6 };
	char other[1024] = WINPR_C_ARRAY_INIT;
	CHECK(mkdir(at("changing"), 0700) == 0);
	CHECK(create_file("changing/a") && create_file("changing/b") && create_file("changing/c"));
	(void)snprintf(uris, sizeof(uris), "file://%s", at("changing"));
	(void)snprintf(other, sizeof(other), "file://%s", at("folder/b"));
	CHECK(cliprdr.ServerLockClipboardData(&cliprdr, &first) == CHANNEL_RC_OK);
	CHECK(list_files(file, 5, uris, 0) == 4);
	CHECK(unlink(at("changing/a")) == 0);
	CHECK(list_files(file, 5, uris, 0) == 3); /* nothing was read yet */
	const int b = index_of(file, 5, at("changing/b"));
	const int c = index_of(file, 5, at("changing/c"));
	CHECK((b > 0) && (c > 0));
	CHECK(strcmp(read_file(&cliprdr, 5, (UINT32)b, 0, 3), "cha") == 0);
	CHECK(create_file("changing/a") && create_file("changing/not:allowed"));
	CHECK(unlink(at("changing/b")) == 0);
	CHECK(list_files(file, 5, uris, 0) == 3);
	CHECK(index_of(file, 5, at("changing/b")) == b && index_of(file, 5, at("changing/c")) == c);
	CHECK(!read_file(&cliprdr, 5, (UINT32)b, 3, 50)); /* deleted */
	CHECK(list_files(file, 5, other, 0) == 0);
	CHECK(last_error == CLIPRDR_LOCAL_FILES_FAILED && last_name[0] == '\0');
	CHECK(create_file("changing/b"));
	CHECK(!read_file(&cliprdr, 5, (UINT32)b, 0, 50)); /* not the file that was listed */
	CHECK(strcmp(read_file(&cliprdr, 5, (UINT32)c, 0, 50), "changing/c") == 0);
	cliprdr_file_context_set_local_file_holding(file, 0, 0); /* b stays unread */
	usleep(50000);
	CHECK(list_files(file, 5, uris, 0) == 0);
	CHECK(last_error == CLIPRDR_LOCAL_FILES_INVALID_NAME);
	CHECK(index_of(file, 5, at("changing/c")) == c); /* a refusal keeps the last list */
	CHECK(unlink(at("changing/not:allowed")) == 0);
	CHECK(list_files(file, 5, uris, 0) == 4);
	cliprdr_file_context_set_local_file_holding(file, 0, 120000);

	/* The next lock has its own list. */
	CHECK(cliprdr.ServerLockClipboardData(&cliprdr, &second) == CHANNEL_RC_OK);
	CHECK(list_files(file, 6, other, 0) == 1);
	CHECK(index_of(file, 5, at("changing/c")) > 0);
	CHECK(strcmp(cliprdr_file_context_get_local_path(file, 6, 0), at("folder/b")) == 0);

	/* Another file under the same name does not continue the first one. */
	CHECK(strcmp(read_file(&cliprdr, 6, 0, 0, 3), "fol") == 0);
	CHECK(strcmp(read_file(&cliprdr, 6, 0, 3, 3), "der") == 0);
	CHECK(rename(at("folder/b"), at("kept")) == 0 && replace_file("folder/b", "different"));
	CHECK(!read_file(&cliprdr, 6, 0, 6, 3));
	CHECK(!read_file(&cliprdr, 6, 0, 0, 4));
	CHECK(rename(at("kept"), at("folder/b")) == 0);
	CHECK(strcmp(read_file(&cliprdr, 6, 0, 0, 50), "folder/b") == 0);

	/* Also when it was replaced before the first read, by a file or a link. */
	(void)snprintf(uris, sizeof(uris), "file://%s", at("single"));
	CHECK(create_file("single"));
	CHECK(list_files(file, 6, uris, 0) == 1);
	CHECK(replace_file("single.new", "longer than before"));
	CHECK(rename(at("single.new"), at("single")) == 0);
	CHECK(!read_file(&cliprdr, 6, 0, 0, 50));
	CHECK(list_files(file, 6, uris, 0) == 1);
	CHECK(unlink(at("single")) == 0 && symlink(at("outside/secret"), at("single")) == 0);
	CHECK(!read_file(&cliprdr, 6, 0, 0, 50));
	CHECK(unlink(at("single")) == 0);

	/* A link that replaced a file, a folder on the way or the copied folder is not followed. */
	(void)snprintf(uris, sizeof(uris), "file://%s", at("folder"));
	CHECK(list_files(file, 6, uris, 0) == 6);
	const int a = index_of(file, 6, at("folder/a"));
	const int inner = index_of(file, 6, at("folder/inner/c"));
	CHECK((a > 0) && (inner > 0));
	CHECK(strcmp(read_file(&cliprdr, 6, (UINT32)inner, 0, 50), "folder/inner/c") == 0);
	CHECK(!read_file(&cliprdr, 6, 0, 0, 50)); /* a folder */
	CHECK(rename(at("folder/a"), at("kept")) == 0);
	CHECK(symlink(at("outside/secret"), at("folder/a")) == 0);
	CHECK(!read_file(&cliprdr, 6, (UINT32)a, 0, 50));
	CHECK(unlink(at("folder/a")) == 0 && rename(at("kept"), at("folder/a")) == 0);
	CHECK(strcmp(read_file(&cliprdr, 6, (UINT32)a, 0, 50), "folder/a") == 0);
	CHECK(create_file("outside/c"));
	CHECK(rename(at("folder/inner"), at("moved")) == 0);
	CHECK(symlink(at("outside"), at("folder/inner")) == 0);
	CHECK(!read_file(&cliprdr, 6, (UINT32)inner, 0, 50));
	CHECK(unlink(at("folder/inner")) == 0 && rename(at("moved"), at("folder/inner")) == 0);
	CHECK(rename(at("folder"), at("moved")) == 0 && symlink(at("outside"), at("folder")) == 0);
	CHECK(create_file("outside/a"));
	CHECK(!read_file(&cliprdr, 6, (UINT32)a, 0, 50));
	CHECK(unlink(at("folder")) == 0 && rename(at("moved"), at("folder")) == 0);

	/* Entries count folders, and what is inside them. */
	const CLIPRDR_LOCK_CLIPBOARD_DATA third = { .clipDataId = 7 };
	CHECK(cliprdr.ServerLockClipboardData(&cliprdr, &third) == CHANNEL_RC_OK);
	CHECK(list_files(file, 7, uris, 5) == 0);
	CHECK(last_error == CLIPRDR_LOCAL_FILES_TOO_MANY && last_name[0] == '\0');
	CHECK(list_files(file, 7, uris, 6) == 6);

	/* Names Windows does not allow, inside a folder and copied themselves. WinPR reads "x." as
	 * "x" when there is one. */
	CHECK(mkdir(at("names"), 0700) == 0 && create_file("names/x"));
	(void)snprintf(uris, sizeof(uris), "file://%s", at("names"));
	const char* invalid[] = { "c\\d", "x.", "two..", "tab\there", "a:b", "NUL" };
	for (size_t x = 0; x < ARRAYSIZE(invalid); x++)
	{
		(void)snprintf(name, sizeof(name), "names/%s", invalid[x]);
		CHECK(create_file(name));
		CHECK(list_files(file, 7, uris, 0) == 0);
		CHECK(last_error == CLIPRDR_LOCAL_FILES_INVALID_NAME);
		CHECK(strcmp(last_name, invalid[x]) == 0);
		(void)snprintf(other, sizeof(other), "file://%s", at(name));
		CHECK(list_files(file, 7, other, 0) == 0);
		CHECK(last_error == CLIPRDR_LOCAL_FILES_INVALID_NAME);
		CHECK(strcmp(last_name, invalid[x]) == 0);
		CHECK(unlink(at(name)) == 0);
	}
	/* A space at the end is a problem for folders only. */
	CHECK(mkdir(at("names/space "), 0700) == 0);
	CHECK(list_files(file, 7, uris, 0) == 0);
	CHECK(last_error == CLIPRDR_LOCAL_FILES_INVALID_NAME && strcmp(last_name, "space ") == 0);
	(void)snprintf(other, sizeof(other), "file://%s/", at("names/space%20"));
	CHECK(list_files(file, 7, other, 0) == 0);
	CHECK(last_error == CLIPRDR_LOCAL_FILES_INVALID_NAME && strcmp(last_name, "space ") == 0);
	CHECK(rmdir(at("names/space ")) == 0);
	CHECK(mkdir(at("names/a space"), 0700) == 0 && create_file("names/space "));
	CHECK(list_files(file, 7, uris, 0) == 4);
	CHECK(rmdir(at("names/a space")) == 0 && unlink(at("names/space ")) == 0);
	/* The custom icon of a folder is left out. */
	CHECK(create_file("names/Icon\r"));
	CHECK(list_files(file, 7, uris, 0) == 2);

	/* 92 characters, but 280 bytes. */
	(void)strncpy(name, "names/", sizeof(name) - 1);
	for (size_t x = 0; x < 92; x++)
		(void)strncat(name, "\xe6\xbc\xa2", sizeof(name) - strlen(name) - 1);
	(void)strncat(name, ".txt", sizeof(name) - strlen(name) - 1);
	CHECK(create_file(name));
	CHECK(list_files(file, 7, uris, 0) == 3);
	CHECK(index_of(file, 7, at(name)) > 0);

	/* A path of 259 characters fits, one more does not. */
	(void)strncpy(name, "deep", sizeof(name) - 1);
	CHECK(mkdir(at(name), 0700) == 0);
	while (strlen(name) < 250)
	{
		(void)strncat(name, (strlen(name) < 240) ? "/folder89" : "/f", sizeof(name) - strlen(name) - 1);
		CHECK(mkdir(at(name), 0700) == 0);
	}
	(void)strncat(name, "/", sizeof(name) - strlen(name) - 1);
	while (strlen(name) < 259)
		(void)strncat(name, "x", sizeof(name) - strlen(name) - 1);
	CHECK(create_file(name));
	(void)snprintf(uris, sizeof(uris), "file://%s", at("deep"));
	CHECK(list_files(file, 7, uris, 0) > 20);
	(void)strncat(name, "y", sizeof(name) - strlen(name) - 1);
	CHECK(create_file(name));
	CHECK(list_files(file, 7, uris, 0) == 0);
	CHECK(last_error == CLIPRDR_LOCAL_FILES_PATH_TOO_LONG);
	CHECK(strcmp(last_name, strrchr(name, '/') + 1) == 0);

	/* What cannot be read is refused by name. */
	CHECK(mkdir(at("private"), 0700) == 0 && mkdir(at("private/locked"), 0) == 0);
	(void)snprintf(uris, sizeof(uris), "file://%s", at("private"));
	if (geteuid() != 0)
	{
		CHECK(list_files(file, 7, uris, 0) == 0);
		CHECK(last_error == CLIPRDR_LOCAL_FILES_UNREADABLE && strcmp(last_name, "locked") == 0);
	}
	CHECK(chmod(at("private/locked"), 0700) == 0);
	CHECK(create_file("private/no access") && chmod(at("private/no access"), 0) == 0);
	(void)snprintf(other, sizeof(other), "file://%s", at("private/no access"));
	if (geteuid() != 0)
	{
		CHECK(list_files(file, 7, uris, 0) == 0);
		CHECK(last_error == CLIPRDR_LOCAL_FILES_UNREADABLE && strcmp(last_name, "no access") == 0);
		CHECK(list_files(file, 7, other, 0) == 0);
		CHECK(last_error == CLIPRDR_LOCAL_FILES_UNREADABLE && strcmp(last_name, "no access") == 0);
	}
	(void)snprintf(uris, sizeof(uris), "file://%s", at("missing"));
	CHECK(list_files(file, 7, uris, 0) == 0);
	CHECK(last_error == CLIPRDR_LOCAL_FILES_UNREADABLE && strcmp(last_name, "missing") == 0);

	/* Files that stay open. The server gets what was listed, whatever happens to the file. */
	CHECK(mkdir(at("held"), 0700) == 0 && create_file("held/saved") && create_file("held/gone"));
	CHECK(create_file("held/linked") && create_file("held/longer") && create_file("held/shorter"));
	(void)snprintf(uris, sizeof(uris), "file://%s", at("held"));
	cliprdr_file_context_set_local_file_holding(file, 100, 120000);
	CHECK(list_files(file, 7, uris, 0) == 6);
	const UINT32 saved = (UINT32)index_of(file, 7, at("held/saved"));
	const UINT32 gone = (UINT32)index_of(file, 7, at("held/gone"));
	const UINT32 linked = (UINT32)index_of(file, 7, at("held/linked"));
	const UINT32 longer = (UINT32)index_of(file, 7, at("held/longer"));
	const UINT32 shorter = (UINT32)index_of(file, 7, at("held/shorter"));
	CHECK(is_open("held/saved") && is_open("held/linked") && is_open("held/longer"));
	CHECK(strcmp(read_file(&cliprdr, 7, saved, 0, 5), "held/") == 0);
	CHECK(replace_file("saved.new", "something longer"));
	CHECK(rename(at("saved.new"), at("held/saved")) == 0);
	CHECK(strcmp(read_file(&cliprdr, 7, saved, 5, 50), "saved") == 0);
	CHECK(unlink(at("held/gone")) == 0);
	CHECK(strcmp(read_file(&cliprdr, 7, gone, 0, 50), "held/gone") == 0);
	CHECK(unlink(at("held/linked")) == 0);
	CHECK(symlink(at("outside/secret"), at("held/linked")) == 0);
	CHECK(strcmp(read_file(&cliprdr, 7, linked, 0, 50), "held/linked") == 0);
	/* Changed in place: never more than the server expects, and not less either. */
	CHECK(change_file("held/longer", "held/LONGER and more"));
	CHECK(strcmp(read_file(&cliprdr, 7, longer, 0, 5), "held/") == 0);
	CHECK(is_open("held/longer"));
	CHECK(strcmp(read_file(&cliprdr, 7, longer, 5, 50), "LONGER") == 0);
	CHECK(!is_open("held/longer")); /* read to its end */
	CHECK(change_file("held/shorter", "held"));
	CHECK(!read_file(&cliprdr, 7, shorter, 0, 50));

	/* Beyond the limit, a file is not kept open. */
	const CLIPRDR_LOCK_CLIPBOARD_DATA fourth = { .clipDataId = 8 };
	const CLIPRDR_UNLOCK_CLIPBOARD_DATA unlock = { .clipDataId = 8 };
	CHECK(mkdir(at("two"), 0700) == 0 && create_file("two/a") && create_file("two/b"));
	(void)snprintf(uris, sizeof(uris), "file://%s", at("two"));
	CHECK(cliprdr.ServerLockClipboardData(&cliprdr, &fourth) == CHANNEL_RC_OK);
	cliprdr_file_context_set_local_file_holding(file, 1, 120000);
	CHECK(list_files(file, 8, uris, 0) == 3);
	CHECK(is_open("two/a") != is_open("two/b"));

	/* The server unlocks the list, or stops reading without telling. */
	CHECK(cliprdr.ServerUnlockClipboardData(&cliprdr, &unlock) == CHANNEL_RC_OK);
	CHECK(!is_open("two/a") && !is_open("two/b"));
	(void)cliprdr_file_context_uninit(file, &cliprdr);
	cliprdr_file_context_free(file); /* does not wait for the files of the other lists */
	file = cliprdr_file_context_new(nullptr);
	CHECK(file && cliprdr_file_context_init(file, &cliprdr));
	cliprdr_file_context_set_local_file_holding(file, 100, 500);
	CHECK(cliprdr.ServerLockClipboardData(&cliprdr, &fourth) == CHANNEL_RC_OK);
	for (int x = 0; x < 2; x++)
	{
		CHECK(list_files(file, 8, uris, 0) == 3);
		const UINT32 first_file = (UINT32)index_of(file, 8, at("two/a"));
		for (UINT32 y = 0; y < 4; y++)
		{
			usleep(200000);
			CHECK(strncmp(read_file(&cliprdr, 8, first_file, y, 1), &"two/a"[y], 1) == 0);
		}
		CHECK(is_open("two/a") && is_open("two/b"));
		usleep(1000000);
		CHECK(!is_open("two/a") && !is_open("two/b"));
		CHECK(strcmp(read_file(&cliprdr, 8, first_file, 4, 1), "a") == 0);
		usleep(600000); /* or the next request repeats this list */
	}

	rc = 0;
fail:
	if (file)
		(void)cliprdr_file_context_uninit(file, &cliprdr);
	cliprdr_file_context_free(file);
	(void)snprintf(command, sizeof(command), "/bin/rm -rf '%s'", root);
	if (strlen(root) > 5)
		(void)system(command);
	return rc;
}
