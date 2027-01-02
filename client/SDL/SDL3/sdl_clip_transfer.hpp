/* SPDX-License-Identifier: Apache-2.0 */
/* Receives remote clipboard files into a folder the launcher chose (macOS launcher bridge). */
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <winpr/file.h>
#include <winpr/shell.h>

/** One entry of the remote file list, with a validated relative path. */
struct SdlClipFile
{
	std::string path; /* '/' separated, each component checked */
	bool directory = false;
	std::optional<std::uint64_t> size;
	std::optional<std::int64_t> modified; /* seconds since the Unix epoch */
	std::uint32_t listIndex = 0;          /* index in the server file list */
};

/** The remote file list of one clipboard offer. */
struct SdlClipFileList
{
	/* Larger offers are not put on the macOS pasteboard when the launcher receives
	 * files itself: Finder reads pasteboard files synchronously, which blocks the
	 * session window for the whole download. */
	static constexpr std::uint64_t finderByteLimit = 16ull * 1024 * 1024;
	static constexpr std::size_t finderEntryLimit = 256;

	std::vector<SdlClipFile> files;
	std::size_t topLevelCount = 0;
	std::size_t fileCount = 0;               /* regular files */
	std::optional<std::uint64_t> totalBytes; /* set when every file has a size */

	/** Reads server descriptors. Fails for unsafe or malformed names. */
	[[nodiscard]] static bool fromDescriptors(const FILEDESCRIPTORW* descriptors, std::size_t count,
	                                          SdlClipFileList& list);
	/** Reads a CLIPRDR file list (FileGroupDescriptorW data). */
	[[nodiscard]] static bool parse(const std::uint8_t* data, std::size_t size,
	                                SdlClipFileList& list);

	/** The file at an index of files, alone and without its folders. Empty for a folder. */
	[[nodiscard]] std::optional<SdlClipFileList> single(std::size_t index) const;

	/** The entries at these indexes of files, with their folders, in the order of the list.
	 * Empty when there is none, or when an index is unknown. */
	[[nodiscard]] std::optional<SdlClipFileList>
	select(const std::vector<std::uint64_t>& indexes) const;

	/** Whether two entries would get the same path on a Mac volume, which usually ignores case.
	 * Windows can copy files of several folders at once, for example from search results. */
	[[nodiscard]] bool hasSameNames() const;

	/** Whether Finder paste may read this offer without a long block. */
	[[nodiscard]] bool smallEnoughForFinder() const;
};

enum class SdlClipPhase
{
	Preparing,
	Copying,
	Finished,
	Cancelled,
	Failed
};

enum class SdlClipFailure
{
	None,
	SourceChanged,
	Disconnected,
	Unavailable,
	Destination,
	TimedOut,
	Busy,
	/* local files that are not announced to the server */
	TooManyFiles,
	TooSlow,
	InvalidName,
	PathTooLong,
	Unreadable
};

[[nodiscard]] const char* sdlClipPhaseName(SdlClipPhase phase);
[[nodiscard]] const char* sdlClipFailureName(SdlClipFailure failure);

/** A progress snapshot. Byte totals and counts stay stable once known. */
struct SdlClipProgress
{
	std::uint64_t sequence = 0;
	SdlClipPhase phase = SdlClipPhase::Preparing;
	std::uint64_t completedBytes = 0;
	std::optional<std::uint64_t> totalBytes;
	std::optional<std::size_t> fileIndex; /* 1-based, among regular files */
	std::optional<std::size_t> fileCount;
	std::string fileName; /* base name of the current file */
	SdlClipFailure failure = SdlClipFailure::None;

	[[nodiscard]] bool terminal() const
	{
		return phase == SdlClipPhase::Finished || phase == SdlClipPhase::Cancelled ||
		       phase == SdlClipPhase::Failed;
	}
};

/** Reads remote file contents. Called on the transfer thread only. */
class SdlClipSource
{
  public:
	enum class Status
	{
		Ok,
		Failed,
		TimedOut,
		Cancelled,
		Disconnected,
		Changed
	};

	virtual ~SdlClipSource() = default;
	[[nodiscard]] virtual Status size(std::uint32_t listIndex, std::uint64_t& size) = 0;
	[[nodiscard]] virtual Status read(std::uint32_t listIndex, std::uint64_t offset,
	                                  std::uint32_t length, std::vector<std::uint8_t>& data) = 0;
};

/** Copies one file list into a destination folder.
 *
 * Names that already exist get a " (2)" suffix, as in Windows; nothing is
 * overwritten and no symbolic link is followed. Each file is written under a hidden
 * temporary name and renamed into place only once complete. Cancellation or failure
 * removes the incomplete file; files that were already complete are kept. */
class SdlClipTransfer
{
  public:
	using Report = std::function<void(const SdlClipProgress&)>;
	using Clock = std::chrono::steady_clock;

	static constexpr std::uint32_t chunkSize = 1024 * 1024;
	static constexpr std::chrono::milliseconds reportInterval{ 250 };

	/* destination is an open directory descriptor; the transfer closes it. A negative one
	 * fails the transfer, with destinationError as the reason in the summary. */
	SdlClipTransfer(SdlClipFileList list, int destination, SdlClipSource& source, Report report,
	                const std::atomic<bool>& cancelled, int destinationError = 0);
	~SdlClipTransfer();
	SdlClipTransfer(const SdlClipTransfer&) = delete;
	SdlClipTransfer& operator=(const SdlClipTransfer&) = delete;

	/** Runs to completion and returns the terminal snapshot, which is also reported. */
	SdlClipProgress run();

	/** How run() ended, for the log: reason, step, system error and progress. Never
	 * contains a file name or path. */
	[[nodiscard]] std::string summary() const;

	/** Opens an absolute directory path without following symbolic links. Sets errno. */
	[[nodiscard]] static int openDestination(const std::string& path);

  private:
	struct Outcome
	{
		SdlClipPhase phase = SdlClipPhase::Copying;
		SdlClipFailure failure = SdlClipFailure::None;
		const char* step = nullptr; /* what failed, for the log */
		int error = 0;              /* errno of a failed local step */
	};

	/* Reads errno, so call it right after the step that failed. */
	[[nodiscard]] static Outcome destinationFailure(const char* step);
	[[nodiscard]] Outcome prepare();
	[[nodiscard]] Outcome copyEntry(const SdlClipFile& file);
	[[nodiscard]] Outcome download(int parent, const SdlClipFile& file);
	[[nodiscard]] static Outcome sourceFailure(SdlClipSource::Status status, const char* step);
	/* Whether a numbered name belongs to another entry of the list in the same folder. */
	[[nodiscard]] bool takenByList(const std::string& folder, const std::string& candidate,
	                               unsigned attempt) const;
	/* Opens a folder of the list in its open parent, and creates it the first time. */
	[[nodiscard]] int openFolder(int parent, const std::string& path);
	/* Opens the folder of an entry, and creates it when the list did not name it before. */
	[[nodiscard]] int parentFolder(const std::string& path);
	void report(bool force);
	SdlClipProgress finish(Outcome outcome);

	SdlClipFileList _list;
	int _destination;
	int _destinationError; /* errno when the folder could not be opened */
	SdlClipSource& _source;
	Report _report;
	const std::atomic<bool>& _cancelled;
	SdlClipProgress _progress;
	Outcome _ended;
	Clock::time_point _lastReport{};
	std::unordered_map<std::string, std::string> _folders; /* local name by path in the list */
	std::unordered_set<std::string> _listedPaths; /* also of folders, in lower case */
};
