/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * X11 Clipboard Redirection
 *
 * Copyright 2010-2011 Vic Lee
 * Copyright 2023 Armin Novak <armin.novak@thincst.com>
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef FREERDP_CLIENT_X11_CLIPRDR_FILE_H
#define FREERDP_CLIENT_X11_CLIPRDR_FILE_H

#include <winpr/clipboard.h>

#include <freerdp/client/cliprdr.h>

#ifdef __cplusplus
extern "C"
{
#endif

	typedef struct cliprdr_file_context CliprdrFileContext;

	FREERDP_API void cliprdr_file_context_free(CliprdrFileContext* file);

	WINPR_ATTR_MALLOC(cliprdr_file_context_free, 1)
	WINPR_ATTR_NODISCARD
	FREERDP_API CliprdrFileContext* cliprdr_file_context_new(void* context);

	/**! \brief returns if the implementation supports pasting files in a client file browser.
	 *
	 * \param file the file context to query
	 *
	 * \return \b TRUE if files can be pasted locally, \b FALSE if not (e.g. no FUSE, ...)
	 */
	WINPR_ATTR_NODISCARD
	FREERDP_API BOOL cliprdr_file_context_has_local_support(CliprdrFileContext* file);

	/**! \brief sets state of local file paste support
	 *
	 * \param file the file context to update
	 * \param available \b TRUE if the client supports pasting files to local file browsers, \b
	 * FALSE otherwise
	 *
	 * \return \b TRUE for success, \b FALSE otherwise
	 */
	WINPR_ATTR_NODISCARD
	FREERDP_API BOOL cliprdr_file_context_set_locally_available(CliprdrFileContext* file,
	                                                            BOOL available);

	WINPR_ATTR_NODISCARD
	FREERDP_API BOOL cliprdr_file_context_remote_set_flags(CliprdrFileContext* file, UINT32 flags);

	WINPR_ATTR_NODISCARD
	FREERDP_API UINT32 cliprdr_file_context_remote_get_flags(CliprdrFileContext* file);

	WINPR_ATTR_NODISCARD
	FREERDP_API UINT32 cliprdr_file_context_current_flags(CliprdrFileContext* file);

	WINPR_ATTR_NODISCARD
	FREERDP_API void* cliprdr_file_context_get_context(CliprdrFileContext* file);

	FREERDP_API BOOL cliprdr_file_context_init(CliprdrFileContext* file,
	                                           CliprdrClientContext* cliprdr);

	FREERDP_API BOOL cliprdr_file_context_uninit(CliprdrFileContext* file,
	                                             CliprdrClientContext* cliprdr);

	FREERDP_API BOOL cliprdr_file_context_clear(CliprdrFileContext* file);

	WINPR_ATTR_NODISCARD
	FREERDP_API UINT
	cliprdr_file_context_notify_new_server_format_list(CliprdrFileContext* file_context);

	WINPR_ATTR_NODISCARD
	FREERDP_API UINT
	cliprdr_file_context_notify_new_client_format_list(CliprdrFileContext* file_context);

	/** \brief updates the files the client announces to the server
	 *
	 * \param file the file context to update
	 * \param data the file list
	 * \param size the length of the file list
	 *
	 * \return \b TRUE for success, \b FALSE otherwise
	 */
	FREERDP_API BOOL cliprdr_file_context_update_client_data(CliprdrFileContext* file,
	                                                         const char* data, size_t size);
	/** \brief updates the files the server announces to the client
	 *
	 * \param file the file context to update
	 * \param clip the clipboard instance to use
	 * \param data the file list [MS-RDPECLIP] 2.2.5.2.3 Packed File List (CLIPRDR_FILELIST)
	 * \param size the length of the file list
	 *
	 * \return \b TRUE for success, \b FALSE otherwise
	 */
	WINPR_ATTR_NODISCARD
	FREERDP_API BOOL cliprdr_file_context_update_server_data(CliprdrFileContext* file,
	                                                         wClipboard* clip, const void* data,
	                                                         size_t size);

	/** \brief returns the server clipboard data in a format, like \b SDL_ClipboardDataCallback
	 *
	 * \param userdata the \b userdata given to \b cliprdr_file_context_set_local_clipboard_data
	 * \param mime_type the MIME type or clipboard format name of the data
	 * \param size receives the length of the data
	 *
	 * \return the data, owned by the caller of \b cliprdr_file_context_set_local_clipboard_data,
	 * or \b nullptr
	 */
	typedef const void* (*cliprdr_file_context_data_fkt)(void* userdata, const char* mime_type,
	                                                     size_t* size);

	/** Whether the build offers remote files via the native pasteboard. */
	WINPR_ATTR_NODISCARD
	FREERDP_API BOOL cliprdr_file_context_uses_native_pasteboard(void);

	/** Invalidate an old native pasteboard offer, without deleting completed downloads.
	 * Call on the same thread that publishes offers. No-op in other builds. */
	FREERDP_API void cliprdr_file_context_invalidate_native_offer(void);

	/** Publish previously received native file descriptors. No network request is made here. */
	WINPR_ATTR_NODISCARD
	FREERDP_API BOOL cliprdr_file_context_offer_native_files(
	    CliprdrFileContext* file, const void* data, size_t size,
	    cliprdr_file_context_data_fkt fkt, void* userdata, const char** mime_types, size_t count);

	/** Requests remote file contents and waits for the reply, on any thread except the
	 * clipboard channel thread. clipDataId is optional; cancel is an optional event.
	 * Returns CHANNEL_RC_OK, ERROR_CANCELLED, ERROR_TIMEOUT, ERROR_INVALID_DATA (the server
	 * failed the request), ERROR_BUSY or ERROR_NOT_CONNECTED. *pdata must be freed.
	 * Only builds with native pasteboard support implement it (ERROR_NOT_SUPPORTED). */
	WINPR_ATTR_NODISCARD
	FREERDP_API UINT cliprdr_file_context_request_contents(
	    CliprdrFileContext* file, UINT32 listIndex, UINT32 flags, UINT64 offset, UINT32 size,
	    const UINT32* clipDataId, HANDLE cancel, UINT32 timeout, BYTE** pdata, UINT32* plen);

	/** A range of a local file that was just sent to the server. */
	typedef struct
	{
		UINT32 clipDataId; /* the lock the server reads under, 0 without one */
		UINT32 listIndex;  /* index in the announced file list */
		size_t count;      /* entries in that list */
		UINT64 offset;
		size_t length;
	} CLIPRDR_LOCAL_FILE_READ;

	/** Whether the server may read on. FALSE fails its request, which ends the copy there. */
	typedef BOOL (*cliprdr_local_file_allow_fn)(void* userdata, UINT32 clipDataId, UINT32 listIndex,
	                                            UINT64 offset);
	typedef void (*cliprdr_local_file_read_fn)(void* userdata, const CLIPRDR_LOCAL_FILE_READ* read);
	typedef void (*cliprdr_local_files_unlocked_fn)(void* userdata, UINT32 clipDataId);

	/** Decides about and reports what the server reads from local clipboard files, and reports
	 * when it unlocks them. Each callback is optional. Called on the clipboard channel thread.
	 * Set them before \b cliprdr_file_context_init. */
	FREERDP_API void cliprdr_file_context_set_local_read_callbacks(
	    CliprdrFileContext* file, cliprdr_local_file_allow_fn allow, cliprdr_local_file_read_fn read,
	    cliprdr_local_files_unlocked_fn unlocked, void* userdata);

	/** Why \b cliprdr_file_context_list_local_files refused the files. */
	typedef enum
	{
		CLIPRDR_LOCAL_FILES_OK,
		CLIPRDR_LOCAL_FILES_FAILED,
		CLIPRDR_LOCAL_FILES_TOO_MANY,
		CLIPRDR_LOCAL_FILES_TOO_SLOW,
		CLIPRDR_LOCAL_FILES_UNREADABLE,
		CLIPRDR_LOCAL_FILES_INVALID_NAME, /* not allowed on Windows */
		CLIPRDR_LOCAL_FILES_PATH_TOO_LONG /* for a file list entry */
	} CLIPRDR_LOCAL_FILES_ERROR;

	/** Lists local files for the server, with everything inside folders.
	 *
	 * An alternative to \b cliprdr_file_context_update_client_data and a conversion by WinPR,
	 * which read the folders twice. The list returned here is the one later reads refer to, so an
	 * index always means the same file. Links inside folders are left out.
	 *
	 * The files stay open until the server has read them, so it gets what was listed also when a
	 * file is replaced or deleted meanwhile. See \b cliprdr_file_context_set_local_file_holding.
	 * Files beyond that limit are opened again for each read, which fails for a replaced or deleted
	 * file, and for one behind a link that was not there before. The server never gets more of a
	 * file than the size in the list, and a read fails when the file became shorter.
	 *
	 * While the server still reads files of the same URI list under the same lock, it gets the
	 * list it already has.
	 *
	 * \param uris a text/uri-list
	 * \param maxEntries the limit for files and folders, 0 for none
	 * \param maxMilliseconds the limit for the time, checked between files, 0 for none
	 * \param descriptors the list, to be freed by the caller
	 * \param name receives the name of the refused file without its folder, or an empty string
	 *
	 * After a refusal the previous list stays. Not implemented on Windows
	 * (CLIPRDR_LOCAL_FILES_FAILED). */
	WINPR_ATTR_NODISCARD
	FREERDP_API CLIPRDR_LOCAL_FILES_ERROR cliprdr_file_context_list_local_files(
	    CliprdrFileContext* file, const char* uris, size_t size, size_t maxEntries,
	    UINT32 maxMilliseconds, FILEDESCRIPTORW** descriptors, UINT32* count, char* name,
	    size_t nameSize);

	/** Limits how many files of a list stay open (5000 by default), and for how many milliseconds
	 * after the last read (120000 by default). That silence also decides whether the server still
	 * reads a list. Raises the limit of the process for open files when needed. Set it before
	 * files are listed. */
	FREERDP_API void cliprdr_file_context_set_local_file_holding(CliprdrFileContext* file,
	                                                             size_t limit, UINT32 maxSilence);

	/** The path of an announced local file or folder. Only valid within a read callback. */
	WINPR_ATTR_NODISCARD
	FREERDP_API const char* cliprdr_file_context_get_local_path(CliprdrFileContext* file,
	                                                            UINT32 clipDataId, size_t index);

	/** The size of a listed local file when it was listed, 0 for a folder. */
	WINPR_ATTR_NODISCARD
	FREERDP_API UINT64 cliprdr_file_context_get_local_size(CliprdrFileContext* file,
	                                                       UINT32 clipDataId, size_t index);

	/** Advertises clipboard data locking and allows cliprdr_file_context_lock_remote_data. Off
	 * by default; call it before the client capabilities are sent. Only builds with native
	 * pasteboard support implement it. */
	FREERDP_API void cliprdr_file_context_set_data_locking(CliprdrFileContext* file, BOOL enabled);

	/** Asks the server to keep the current file stream data until it is unlocked.
	 * Returns FALSE when locking is off or the server does not support it. */
	WINPR_ATTR_NODISCARD
	FREERDP_API BOOL cliprdr_file_context_lock_remote_data(CliprdrFileContext* file,
	                                                       UINT32* clipDataId);
	FREERDP_API void cliprdr_file_context_unlock_remote_data(CliprdrFileContext* file,
	                                                         UINT32 clipDataId);

	/** \brief offers the server clipboard on the local clipboard, where only the file context
	 * can offer files there
	 *
	 * On macOS the pasteboard needs one item per file, which a toolkit offering MIME types can
	 * not provide. If \b mime_types contains text/uri-list there, the file list is requested
	 * with \b fkt (format name FileGroupDescriptorW) right away, every file is offered as an
	 * item of its own and downloaded with FILECONTENTS_RANGE only when an application pastes
	 * it. The other \b mime_types are offered along with the files and requested with \b fkt on
	 * paste, so text types become the native text and a private type still identifies the copy
	 * when the local clipboard update comes back.
	 *
	 * Call this from the thread that handles local clipboard events, where the toolkit would
	 * be given the data, and without holding locks \b fkt needs.
	 *
	 * \param file the file context to use
	 * \param fkt the function returning the server data
	 * \param userdata passed to \b fkt
	 * \param mime_types the MIME types the server data is offered as
	 * \param count the number of entries in \b mime_types
	 *
	 * \return \b TRUE if the file context now holds the local clipboard, \b FALSE if the caller
	 * has to offer \b mime_types itself (no server files, no support on this platform)
	 */
	WINPR_ATTR_NODISCARD
	FREERDP_API BOOL cliprdr_file_context_set_local_clipboard_data(
	    CliprdrFileContext* file, cliprdr_file_context_data_fkt fkt, void* userdata,
	    const char** mime_types, size_t count);

	/** \brief returns the files on the local clipboard as text/uri-list, where a toolkit can not
	 * provide them
	 *
	 * On macOS the Finder offers files without a MIME type, so a toolkit working with MIME
	 * types does not see them. Elsewhere this returns \b nullptr and the files are read from
	 * the toolkit as text/uri-list.
	 *
	 * \param file the file context to use
	 * \param size receives the length of the list
	 *
	 * \return a NUL terminated text/uri-list (free with \b free) or \b nullptr
	 */
	WINPR_ATTR_MALLOC(free, 1)
	WINPR_ATTR_NODISCARD
	FREERDP_API char* cliprdr_file_context_get_local_uri_list(CliprdrFileContext* file,
	                                                          size_t* size);

#ifdef __cplusplus
}
#endif

#endif /* FREERDP_CLIENT_X11_CLIPRDR_FILE_H */
