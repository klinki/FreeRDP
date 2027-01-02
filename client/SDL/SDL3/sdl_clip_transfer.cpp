/* SPDX-License-Identifier: Apache-2.0 */
#include "sdl_clip_transfer.hpp"

#include <type_traits>
#include <memory>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits.h>
#include <set>
#include <sstream>
#include <stdio.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

#include <winpr/string.h>
#include <freerdp/utils/cliprdr_utils.h>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#endif

namespace
{
	constexpr std::size_t maxComponent = 255;      /* macOS NAME_MAX, in bytes */
	constexpr unsigned maxNameAttempts = 1000;     /* "name (2)" … "name (1000)" */
	constexpr std::uint64_t unixEpochInFileTime = 116444736000000000ull;
	/* No file is larger. A program that does not know a size may send -1. */
	constexpr std::uint64_t maxFileSize = INT64_MAX;

	bool addSize(std::uint64_t& total, std::uint64_t size)
	{
		if ((size > maxFileSize) || (total > maxFileSize - size))
			return false;
		total += size;
		return true;
	}

	/* Maps a server path (dir\file) to a local relative path (dir/file). */
	bool localPath(const std::string& remote, std::string& local)
	{
		local.clear();
		std::size_t start = 0;
		while (start <= remote.size())
		{
			auto end = remote.find('\\', start);
			if (end == std::string::npos)
				end = remote.size();
			const auto component = remote.substr(start, end - start);
			if (component.empty() || component == "." || component == ".." ||
			    component.size() > maxComponent)
				return false;
			for (const unsigned char c : component)
				if (c < 0x20 || c == 0x7f || c == '/')
					return false;
			if (!local.empty())
				local += '/';
			local += component;
			start = end + 1;
		}
		return !local.empty();
	}

	std::vector<std::string> split(const std::string& path)
	{
		std::vector<std::string> components;
		std::size_t start = 0;
		while (start <= path.size())
		{
			auto end = path.find('/', start);
			if (end == std::string::npos)
				end = path.size();
			components.push_back(path.substr(start, end - start));
			start = end + 1;
		}
		return components;
	}

	/* The same for names a Mac volume usually takes for one: it ignores case, and whether an
	 * accented letter is one character or two. Sheltie compares names the same way. */
	std::string nameKey(std::string text)
	{
#if defined(__APPLE__)
		using Text = std::unique_ptr<std::remove_pointer_t<CFMutableStringRef>, decltype(&CFRelease)>;
		const Text name(CFStringCreateMutable(nullptr, 0), CFRelease);
		if (name)
		{
			CFStringAppendCString(name.get(), text.c_str(), kCFStringEncodingUTF8);
			CFStringNormalize(name.get(), kCFStringNormalizationFormC);
			CFStringLowercase(name.get(), nullptr);
			const auto length = CFStringGetLength(name.get());
			std::string key(static_cast<std::size_t>(
			                    CFStringGetMaximumSizeForEncoding(length, kCFStringEncodingUTF8)),
			                '\0');
			CFIndex used = 0;
			if ((length > 0) &&
			    (CFStringGetBytes(name.get(), CFRangeMake(0, length), kCFStringEncodingUTF8, 0,
			                      false, reinterpret_cast<UInt8*>(key.data()),
			                      static_cast<CFIndex>(key.size()), &used) == length))
			{
				key.resize(static_cast<std::size_t>(used));
				return key;
			}
		}
#endif
		for (auto& c : text)
			if (c >= 'A' && c <= 'Z')
				c = static_cast<char>(c - 'A' + 'a');
		return text;
	}

	std::string parentPath(const std::string& path)
	{
		const auto slash = path.rfind('/');
		return (slash == std::string::npos) ? std::string() : path.substr(0, slash);
	}

	std::string baseName(const std::string& path)
	{
		const auto slash = path.rfind('/');
		return (slash == std::string::npos) ? path : path.substr(slash + 1);
	}

	std::string joined(const std::string& folder, const std::string& name)
	{
		return folder.empty() ? name : folder + "/" + name;
	}

	/* As Windows names them: "Report.pdf", "Report (2).pdf", "Report (3).pdf". */
	std::string candidateName(const std::string& name, unsigned attempt, bool directory)
	{
		if (attempt <= 1)
			return name;
		const auto suffix = " (" + std::to_string(attempt) + ")";
		const auto dot = directory ? std::string::npos : name.rfind('.');
		if (dot == std::string::npos || dot == 0)
			return name + suffix;
		return name.substr(0, dot) + suffix + name.substr(dot);
	}

	int openDirectoryAt(int parent, const std::string& name)
	{
		return openat(parent, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	}

	bool writeAll(int fd, const std::uint8_t* data, std::size_t size)
	{
		while (size > 0)
		{
			const auto n = write(fd, data, size);
			if (n < 0 && errno == EINTR)
				continue;
			if (n <= 0)
				return false;
			data += n;
			size -= static_cast<std::size_t>(n);
		}
		return true;
	}

	class Descriptor
	{
	  public:
		explicit Descriptor(int fd = -1) : _fd(fd)
		{
		}
		~Descriptor()
		{
			reset();
		}
		Descriptor(const Descriptor&) = delete;
		Descriptor& operator=(const Descriptor&) = delete;
		[[nodiscard]] int get() const
		{
			return _fd;
		}
		void reset(int fd = -1)
		{
			if (_fd >= 0)
				close(_fd);
			_fd = fd;
		}
		[[nodiscard]] int release()
		{
			const int fd = _fd;
			_fd = -1;
			return fd;
		}

	  private:
		int _fd;
	};
} // namespace

const char* sdlClipPhaseName(SdlClipPhase phase)
{
	switch (phase)
	{
		case SdlClipPhase::Preparing:
			return "preparing";
		case SdlClipPhase::Copying:
			return "copying";
		case SdlClipPhase::Finished:
			return "finished";
		case SdlClipPhase::Cancelled:
			return "cancelled";
		case SdlClipPhase::Failed:
		default:
			return "failed";
	}
}

const char* sdlClipFailureName(SdlClipFailure failure)
{
	switch (failure)
	{
		case SdlClipFailure::SourceChanged:
			return "sourceChanged";
		case SdlClipFailure::Disconnected:
			return "disconnected";
		case SdlClipFailure::Destination:
			return "destination";
		case SdlClipFailure::TimedOut:
			return "timedOut";
		case SdlClipFailure::Busy:
			return "busy";
		case SdlClipFailure::TooManyFiles:
			return "tooManyFiles";
		case SdlClipFailure::TooSlow:
			return "tooSlow";
		case SdlClipFailure::InvalidName:
			return "invalidName";
		case SdlClipFailure::PathTooLong:
			return "pathTooLong";
		case SdlClipFailure::Unreadable:
			return "unreadable";
		case SdlClipFailure::Unavailable:
		case SdlClipFailure::None:
		default:
			return "unavailable";
	}
}

bool SdlClipFileList::fromDescriptors(const FILEDESCRIPTORW* descriptors, std::size_t count,
                                      SdlClipFileList& list)
{
	list = {};
	if (count > 0 && !descriptors)
		return false;
	if (count > UINT32_MAX)
		return false;

	std::set<std::string> folders;        /* at the top level */
	std::set<std::string> impliedFolders; /* only named in the path of what is inside them */
	bool sizesKnown = true;
	std::uint64_t total = 0;
	for (std::size_t x = 0; x < count; x++)
	{
		const auto& descriptor = descriptors[x];
		char* utf8 = ConvertWCharNToUtf8Alloc(descriptor.cFileName,
		                                      ARRAYSIZE(descriptor.cFileName), nullptr);
		if (!utf8)
			return false;
		const std::string remote(utf8);
		free(utf8);

		SdlClipFile file;
		if (!localPath(remote, file.path))
			return false;
		file.listIndex = static_cast<std::uint32_t>(x);
		file.directory = (descriptor.dwFlags & FD_ATTRIBUTES) &&
		                 (descriptor.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
		if (!file.directory && (descriptor.dwFlags & FD_FILESIZE))
		{
			const auto size =
			    (static_cast<std::uint64_t>(descriptor.nFileSizeHigh) << 32) | descriptor.nFileSizeLow;
			if (size <= maxFileSize)
				file.size = size;
		}
		if (descriptor.dwFlags & FD_WRITESTIME)
		{
			const auto time =
			    (static_cast<std::uint64_t>(descriptor.ftLastWriteTime.dwHighDateTime) << 32) |
			    descriptor.ftLastWriteTime.dwLowDateTime;
			if (time >= unixEpochInFileTime)
				file.modified = static_cast<std::int64_t>((time - unixEpochInFileTime) / 10000000ull);
		}

		const auto slash = file.path.find('/');
		if (slash != std::string::npos)
			impliedFolders.insert(file.path.substr(0, slash));
		else
		{
			list.topLevelCount++;
			if (file.directory)
				folders.insert(file.path);
		}
		if (!file.directory)
		{
			list.fileCount++;
			if (!file.size || !addSize(total, *file.size))
				sizesKnown = false;
		}
		list.files.push_back(std::move(file));
	}
	for (const auto& folder : impliedFolders)
		list.topLevelCount += 1 - folders.count(folder);
	if (sizesKnown)
		list.totalBytes = total;
	return true;
}

bool SdlClipFileList::parse(const std::uint8_t* data, std::size_t size, SdlClipFileList& list)
{
	list = {};
	if (!data || size == 0 || size > UINT32_MAX)
		return false;
	FILEDESCRIPTORW* descriptors = nullptr;
	UINT32 count = 0;
	if (cliprdr_parse_file_list(data, static_cast<UINT32>(size), &descriptors, &count) != 0)
		return false;
	const bool rc = fromDescriptors(descriptors, count, list);
	free(descriptors);
	return rc;
}

std::optional<SdlClipFileList> SdlClipFileList::single(std::size_t index) const
{
	if (index >= files.size() || files[index].directory)
		return std::nullopt;
	SdlClipFileList list;
	list.files.push_back(files[index]);
	auto& file = list.files.front();
	file.path = baseName(file.path);
	list.topLevelCount = 1;
	list.fileCount = 1;
	list.totalBytes = file.size;
	return list;
}

std::optional<SdlClipFileList>
SdlClipFileList::select(const std::vector<std::uint64_t>& indexes) const
{
	const std::set<std::uint64_t> selected(indexes.begin(), indexes.end());
	if (selected.empty() || (*selected.rbegin() >= files.size()))
		return std::nullopt;

	SdlClipFileList list;
	std::set<std::string> topLevel;
	std::optional<std::uint64_t> total = 0;
	for (const auto index : selected)
	{
		const auto& file = files[static_cast<std::size_t>(index)];
		topLevel.insert(file.path.substr(0, file.path.find('/')));
		if (!file.directory)
		{
			list.fileCount++;
			if (total && (!file.size || !addSize(*total, *file.size)))
				total.reset();
		}
		list.files.push_back(file);
	}
	list.topLevelCount = topLevel.size();
	list.totalBytes = total;
	return list;
}

bool SdlClipFileList::hasSameNames() const
{
	std::unordered_set<std::string> paths;
	return std::any_of(files.begin(), files.end(), [&paths](const auto& file) {
		return !paths.insert(nameKey(file.path)).second;
	});
}

bool SdlClipFileList::smallEnoughForFinder() const
{
	return totalBytes && (*totalBytes <= finderByteLimit) && (files.size() <= finderEntryLimit);
}

SdlClipTransfer::SdlClipTransfer(SdlClipFileList list, int destination, SdlClipSource& source,
                                 Report report, const std::atomic<bool>& cancelled,
                                 int destinationError)
    : _list(std::move(list)), _destination(destination), _destinationError(destinationError),
      _source(source),
      _report(std::move(report)), _cancelled(cancelled)
{
	for (const auto& file : _list.files)
	{
		const auto path = nameKey(file.path);
		for (auto end = path.find('/'); end != std::string::npos; end = path.find('/', end + 1))
			_listedPaths.insert(path.substr(0, end));
		_listedPaths.insert(path);
	}
}

SdlClipTransfer::~SdlClipTransfer()
{
	if (_destination >= 0)
		close(_destination);
}

int SdlClipTransfer::openDestination(const std::string& path)
{
	if (path.empty() || path.front() != '/' || path.size() >= PATH_MAX ||
	    path.find('\0') != std::string::npos)
	{
		errno = EINVAL;
		return -1;
	}
	Descriptor directory(open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
	if (directory.get() < 0)
		return -1;
	for (const auto& component : split(path.substr(1)))
	{
		if (component.empty())
			continue; /* "/" itself, or a trailing slash */
		if (component == "." || component == "..")
		{
			errno = EINVAL;
			return -1;
		}
		const int next = openDirectoryAt(directory.get(), component);
		if (next < 0)
			return -1;
		directory.reset(next);
	}
	return directory.release();
}

void SdlClipTransfer::report(bool force)
{
	const auto now = Clock::now();
	if (!force && (now - _lastReport < reportInterval))
		return;
	_lastReport = now;
	_progress.sequence++;
	if (_report)
		_report(_progress);
}

SdlClipProgress SdlClipTransfer::finish(Outcome outcome)
{
	_ended = outcome;
	_progress.phase =
	    (outcome.phase == SdlClipPhase::Copying) ? SdlClipPhase::Finished : outcome.phase;
	_progress.failure =
	    (_progress.phase == SdlClipPhase::Failed) ? outcome.failure : SdlClipFailure::None;
	_progress.sequence++;
	if (_report)
		_report(_progress);
	return _progress;
}

std::string SdlClipTransfer::summary() const
{
	std::ostringstream text;
	text << sdlClipPhaseName(_progress.phase);
	if (_progress.phase == SdlClipPhase::Failed)
	{
		text << " (" << sdlClipFailureName(_progress.failure) << ")";
		if (_ended.step)
			text << " while " << _ended.step;
		if (_ended.error != 0)
			text << ": " << std::generic_category().message(_ended.error);
	}
	if (_progress.fileIndex)
		text << ", file " << *_progress.fileIndex << " of " << _progress.fileCount.value_or(0);
	text << ", " << _progress.completedBytes;
	if (_progress.totalBytes)
		text << " of " << *_progress.totalBytes;
	text << " bytes";
	return text.str();
}

SdlClipTransfer::Outcome SdlClipTransfer::destinationFailure(const char* step)
{
	return { SdlClipPhase::Failed, SdlClipFailure::Destination, step, errno };
}

SdlClipTransfer::Outcome SdlClipTransfer::sourceFailure(SdlClipSource::Status status,
                                                        const char* step)
{
	switch (status)
	{
		case SdlClipSource::Status::Cancelled:
			return { SdlClipPhase::Cancelled, SdlClipFailure::None };
		case SdlClipSource::Status::TimedOut:
			return { SdlClipPhase::Failed, SdlClipFailure::TimedOut, step };
		case SdlClipSource::Status::Disconnected:
			return { SdlClipPhase::Failed, SdlClipFailure::Disconnected, step };
		case SdlClipSource::Status::Changed:
			return { SdlClipPhase::Failed, SdlClipFailure::SourceChanged, step };
		case SdlClipSource::Status::Ok:
		case SdlClipSource::Status::Failed:
		default:
			return { SdlClipPhase::Failed, SdlClipFailure::Unavailable, step };
	}
}

SdlClipTransfer::Outcome SdlClipTransfer::prepare()
{
	_progress.phase = SdlClipPhase::Preparing;
	report(true);

	std::uint64_t total = 0;
	for (auto& file : _list.files)
	{
		if (_cancelled)
			return { SdlClipPhase::Cancelled, SdlClipFailure::None };
		if (file.directory)
			continue;
		if (!file.size)
		{
			std::uint64_t size = 0;
			const auto status = _source.size(file.listIndex, size);
			if (status != SdlClipSource::Status::Ok)
				return sourceFailure(status, "asking for a file size");
			file.size = size;
		}
		if (!addSize(total, *file.size))
			return { SdlClipPhase::Failed, SdlClipFailure::Unavailable, "adding up file sizes" };
	}
	_progress.totalBytes = total;
	_progress.fileCount = _list.fileCount;
	return { SdlClipPhase::Copying, SdlClipFailure::None };
}

bool SdlClipTransfer::takenByList(const std::string& folder, const std::string& candidate,
                                  unsigned attempt) const
{
	return (attempt > 1) && (_listedPaths.count(nameKey(joined(folder, candidate))) > 0);
}

int SdlClipTransfer::openFolder(int parent, const std::string& path)
{
	const auto known = _folders.find(path);
	if (known != _folders.end())
		return openDirectoryAt(parent, known->second);

	const auto folder = parentPath(path);
	const auto name = baseName(path);
	for (unsigned attempt = 1; attempt <= maxNameAttempts; attempt++)
	{
		const auto local = candidateName(name, attempt, true);
		if (takenByList(folder, local, attempt))
			continue;
		if (mkdirat(parent, local.c_str(), 0777) == 0)
		{
			_folders.emplace(path, local);
			return openDirectoryAt(parent, local);
		}
		if (errno != EEXIST)
			return -1;
	}
	return -1;
}

int SdlClipTransfer::parentFolder(const std::string& path)
{
	Descriptor folder(dup(_destination));
	for (auto end = path.find('/'); (end != std::string::npos) && (folder.get() >= 0);
	     end = path.find('/', end + 1))
	{
		const int next = openFolder(folder.get(), path.substr(0, end));
		const int error = errno;
		folder.reset(next);
		errno = error;
	}
	return folder.release();
}

SdlClipTransfer::Outcome SdlClipTransfer::download(int parent, const SdlClipFile& file)
{
	const auto folder = parentPath(file.path);
	const auto name = baseName(file.path);
	_progress.fileIndex = _progress.fileIndex.value_or(0) + 1;
	_progress.fileName = name;
	report(true);

	char temporary[64] = {};
	(void)snprintf(temporary, sizeof(temporary), ".sheltie-%08x%08x.download", arc4random(),
	               arc4random());
	Descriptor output(openat(parent, temporary,
	                         O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666));
	if (output.get() < 0)
		return destinationFailure("creating a file");

	auto discard = [&](Outcome outcome) {
		output.reset();
		(void)unlinkat(parent, temporary, 0);
		return outcome;
	};

	const std::uint64_t size = file.size.value_or(0);
	std::vector<std::uint8_t> data;
	for (std::uint64_t offset = 0; offset < size;)
	{
		if (_cancelled)
			return discard({ SdlClipPhase::Cancelled, SdlClipFailure::None });
		const auto length = static_cast<std::uint32_t>(std::min<std::uint64_t>(chunkSize, size - offset));
		data.clear();
		const auto status = _source.read(file.listIndex, offset, length, data);
		if (status != SdlClipSource::Status::Ok)
			return discard(sourceFailure(status, "reading a file"));
		if (data.empty())
			return discard({ SdlClipPhase::Failed, SdlClipFailure::Unavailable,
			                 "reading a file, which ended early" });
		const auto received = std::min<std::size_t>(data.size(), length);
		if (!writeAll(output.get(), data.data(), received))
			return discard(destinationFailure("writing a file"));
		offset += received;
		_progress.completedBytes += received;
		report(false);
	}

	if (file.modified)
	{
		const timespec times[2] = { { static_cast<time_t>(*file.modified), 0 },
			                        { static_cast<time_t>(*file.modified), 0 } };
		(void)futimens(output.get(), times);
	}
	if (close(output.release()) != 0)
		return discard(destinationFailure("closing a file"));

	/* Cancelled during the last read, or before an empty file. */
	if (_cancelled)
		return discard({ SdlClipPhase::Cancelled, SdlClipFailure::None });

	for (unsigned attempt = 1; attempt <= maxNameAttempts; attempt++)
	{
		const auto local = candidateName(name, attempt, false);
		if (takenByList(folder, local, attempt))
			continue;
		if (renameatx_np(parent, temporary, parent, local.c_str(), RENAME_EXCL) == 0)
			return { SdlClipPhase::Copying, SdlClipFailure::None };
		if (errno != EEXIST)
			break;
	}
	return discard(destinationFailure("renaming a finished file"));
}

SdlClipTransfer::Outcome SdlClipTransfer::copyEntry(const SdlClipFile& file)
{
	Descriptor parent(parentFolder(file.path));
	if (parent.get() < 0)
		return destinationFailure("creating a folder");
	if (!file.directory)
		return download(parent.get(), file);

	Descriptor folder(openFolder(parent.get(), file.path));
	if (folder.get() < 0)
		return destinationFailure("creating a folder");
	return { SdlClipPhase::Copying, SdlClipFailure::None };
}

SdlClipProgress SdlClipTransfer::run()
{
	if (_destination < 0)
		return finish({ SdlClipPhase::Failed, SdlClipFailure::Destination,
		                "opening the destination folder", _destinationError });

	auto outcome = prepare();
	if (outcome.phase != SdlClipPhase::Copying)
		return finish(outcome);

	_progress.phase = SdlClipPhase::Copying;
	report(true);
	for (const auto& file : _list.files)
	{
		if (_cancelled)
			return finish({ SdlClipPhase::Cancelled, SdlClipFailure::None });
		outcome = copyEntry(file);
		if (outcome.phase != SdlClipPhase::Copying)
			return finish(outcome);
	}
	return finish({ SdlClipPhase::Copying, SdlClipFailure::None });
}
