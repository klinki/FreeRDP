/* SPDX-License-Identifier: Apache-2.0 */
/* The server asks for local files by their index in the list WinPR built, and the client reads
 * them from its own list. Both must name the same files. */
#include <stdio.h>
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
	static char buffers[4][512];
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

/* The names WinPR sends to the server, or 0 when it refuses the list. */
static UINT32 remote_list(const char* uris, FILEDESCRIPTORW** files)
{
	UINT32 size = 0;
	wClipboard* clipboard = ClipboardCreate();
	if (!clipboard)
		return 0;
	*files = nullptr;
	const UINT32 source = ClipboardRegisterFormat(clipboard, "text/uri-list");
	const UINT32 target = ClipboardRegisterFormat(clipboard, "FileGroupDescriptorW");
	if (ClipboardSetData(clipboard, source, uris, (UINT32)strlen(uris)))
		*files = ClipboardGetData(clipboard, target, &size);
	ClipboardDestroy(clipboard);
	return *files ? size / sizeof(FILEDESCRIPTORW) : 0;
}

/* Compares both lists and returns the number of entries, or -1. */
static int matching_entries(CliprdrFileContext* file, UINT32 lockId, const char* uris)
{
	int rc = -1;
	FILEDESCRIPTORW* files = nullptr;
	const UINT32 count = remote_list(uris, &files);
	CHECK(count > 0);
	for (UINT32 x = 0; x < count; x++)
	{
		char name[MAX_PATH] = WINPR_C_ARRAY_INIT;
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
	}
	CHECK(!cliprdr_file_context_get_local_path(file, lockId, count));
	rc = (int)count;
fail:
	free(files);
	return rc;
}

int TestClientClipboardFiles(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	int rc = -1;
	char uris[512] = WINPR_C_ARRAY_INIT;
	char command[128] = WINPR_C_ARRAY_INIT;
	CliprdrClientContext cliprdr = WINPR_C_ARRAY_INIT;
	CliprdrFileContext* file = cliprdr_file_context_new(nullptr);

	(void)strncpy(root, "/tmp/TestClientClipboardFiles.XXXXXX", sizeof(root) - 1);
	CHECK(mkdtemp(root));
	CHECK(file && cliprdr_file_context_init(file, &cliprdr));

	CHECK(mkdir(at("folder"), 0700) == 0 && mkdir(at("folder/inner"), 0700) == 0);
	CHECK(mkdir(at("outside"), 0700) == 0 && mkdir(at("folder/empty"), 0700) == 0);
	CHECK(create_file("outside/secret") && create_file("folder/a") && create_file("folder/b"));
	CHECK(create_file("folder/inner/c"));
	/* Out of the folder, back into it, and to nothing. */
	CHECK(symlink(at("outside/secret"), at("folder/file link")) == 0);
	CHECK(symlink(at("outside"), at("folder/inner/folder link")) == 0);
	CHECK(symlink(at("folder"), at("folder/inner/loop")) == 0);
	CHECK(symlink(at("missing"), at("folder/dangling")) == 0);

	/* folder, a, b, inner, c, empty */
	(void)snprintf(uris, sizeof(uris), "file://%s", at("folder"));
	CHECK(cliprdr_file_context_update_client_data(file, uris, strlen(uris)));
	CHECK(matching_entries(file, 0, uris) == 6);

	/* A link the user copied itself stands for its target. */
	CHECK(symlink(at("outside"), at("chosen")) == 0);
	(void)snprintf(uris, sizeof(uris), "file://%s", at("chosen"));
	CHECK(cliprdr_file_context_update_client_data(file, uris, strlen(uris)));
	CHECK(matching_entries(file, 0, uris) == 2);

	/* "%2520" is a literal "%20" in the name, not a space. */
	CHECK(create_file("Report%202026.pdf") && create_file("Report 2026.pdf"));
	(void)snprintf(uris, sizeof(uris), "file://%s", at("Report%25202026.pdf"));
	CHECK(cliprdr_file_context_update_client_data(file, uris, strlen(uris)));
	CHECK(strcmp(cliprdr_file_context_get_local_path(file, 0, 0), at("Report%202026.pdf")) == 0);
	CHECK(matching_entries(file, 0, uris) == 1);
	CHECK(mkdir(at("100%25"), 0700) == 0 && create_file("100%25/50%25"));
	(void)snprintf(uris, sizeof(uris), "file://%s", at("100%2525"));
	CHECK(cliprdr_file_context_update_client_data(file, uris, strlen(uris)));
	CHECK(strcmp(cliprdr_file_context_get_local_path(file, 0, 1), at("100%25/50%25")) == 0);

	/* Files the server locked stay as they are until it locks the next list. */
	const CLIPRDR_LOCK_CLIPBOARD_DATA first = { .clipDataId = 5 };
	const CLIPRDR_LOCK_CLIPBOARD_DATA second = { .clipDataId = 6 };
	char other[512] = WINPR_C_ARRAY_INIT;
	(void)snprintf(uris, sizeof(uris), "file://%s", at("folder/a"));
	(void)snprintf(other, sizeof(other), "file://%s", at("folder/b"));
	CHECK(cliprdr.ServerLockClipboardData(&cliprdr, &first) == CHANNEL_RC_OK);
	CHECK(cliprdr_file_context_update_client_data(file, uris, strlen(uris)));
	CHECK(!cliprdr_file_context_update_client_data(file, other, strlen(other)));
	CHECK(!cliprdr_file_context_update_client_data(file, other, strlen(other)));
	CHECK(strcmp(cliprdr_file_context_get_local_path(file, 5, 0), at("folder/a")) == 0);
	/* A second paste of the same copy reads the folder again, as WinPR does. */
	CHECK(cliprdr_file_context_update_client_data(file, uris, strlen(uris)));
	CHECK(cliprdr.ServerLockClipboardData(&cliprdr, &second) == CHANNEL_RC_OK);
	CHECK(cliprdr_file_context_update_client_data(file, other, strlen(other)));
	CHECK(strcmp(cliprdr_file_context_get_local_path(file, 5, 0), at("folder/a")) == 0);
	CHECK(strcmp(cliprdr_file_context_get_local_path(file, 6, 0), at("folder/b")) == 0);

	/* Limits are off by default. Entries count folders, and what is inside them. */
	const CLIPRDR_LOCK_CLIPBOARD_DATA third = { .clipDataId = 7 };
	char name[64] = WINPR_C_ARRAY_INIT;
	CHECK(cliprdr.ServerLockClipboardData(&cliprdr, &third) == CHANNEL_RC_OK);
	CHECK(create_file("folder/c\\d"));
	(void)snprintf(uris, sizeof(uris), "file://%s", at("folder"));
	CHECK(cliprdr_file_context_update_client_data(file, uris, strlen(uris)));
	CHECK(cliprdr_file_context_get_local_files_error(file, name, sizeof(name)) ==
	      CLIPRDR_LOCAL_FILES_OK);
	cliprdr_file_context_set_local_file_limits(file, 100, 60000);
	CHECK(!cliprdr_file_context_update_client_data(file, uris, strlen(uris)));
	CHECK(cliprdr_file_context_get_local_files_error(file, name, sizeof(name)) ==
	      CLIPRDR_LOCAL_FILES_INVALID_NAME);
	CHECK(strcmp(name, "c\\d") == 0);
	CHECK(!cliprdr_file_context_get_local_path(file, 7, 0));
	(void)snprintf(other, sizeof(other), "file://%s", at("folder/c\\d"));
	CHECK(!cliprdr_file_context_update_client_data(file, other, strlen(other)));
	CHECK(unlink(at("folder/c\\d")) == 0);
	cliprdr_file_context_set_local_file_limits(file, 5, 60000);
	CHECK(!cliprdr_file_context_update_client_data(file, uris, strlen(uris)));
	CHECK(cliprdr_file_context_get_local_files_error(file, name, sizeof(name)) ==
	      CLIPRDR_LOCAL_FILES_TOO_MANY);
	CHECK(name[0] == '\0');
	cliprdr_file_context_set_local_file_limits(file, 6, 60000);
	CHECK(cliprdr_file_context_update_client_data(file, uris, strlen(uris)));
	CHECK(cliprdr_file_context_get_local_files_error(file, name, sizeof(name)) ==
	      CLIPRDR_LOCAL_FILES_OK);
	CHECK(matching_entries(file, 7, uris) == 6);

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
