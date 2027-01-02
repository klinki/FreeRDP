/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "sdl_clip_transfer.hpp"

/** Follows what the server reads from local clipboard files, to report a paste on the server.
 *
 * The server only asks for file ranges. It does not announce a paste or its end: a paste starts
 * with the first read, is complete once every file was read to its end, and has stopped when the
 * server unlocks the files before that. Windows often keeps the lock after a cancelled paste, so
 * the receiver of these reports has to treat a long silence as the end, too. */
class SdlClipUpload
{
  public:
	using Clock = std::chrono::steady_clock;

	/* Most pastes are over before anyone could read a progress report. */
	static constexpr std::chrono::milliseconds quietTime{ 1000 };
	static constexpr std::chrono::milliseconds reportInterval{ 250 };

	struct Report
	{
		std::string id;
		SdlClipProgress progress;
	};
	using Reports = std::vector<Report>;

	/** Whether a read belongs to a paste that is already followed. If not, call begin first. */
	[[nodiscard]] bool follows(std::uint32_t lock, std::size_t index, std::uint64_t offset) const
	{
		const auto found = _pastes.find(lock);
		if (found == _pastes.end() || index >= found->second.files.size())
			return false;
		/* Reading a file from its start again means that the user pasted again. */
		return offset > 0 || found->second.files[index].reached == 0;
	}

	/** Starts a paste. Sizes are in list order, 0 for folders and empty files. */
	[[nodiscard]] Reports begin(std::uint32_t lock, const std::vector<std::uint64_t>& sizes,
	                            Clock::time_point now)
	{
		auto reports = stop(lock);
		Paste paste;
		paste.id = "upload-" + std::to_string(++_lastId);
		paste.started = now;
		std::uint64_t total = 0;
		std::size_t count = 0;
		for (const auto size : sizes)
		{
			paste.files.push_back({ size, 0 });
			total += size;
			count += (size > 0) ? 1 : 0;
		}
		paste.progress.phase = SdlClipPhase::Copying;
		paste.progress.totalBytes = total;
		paste.progress.fileCount = count;
		_pastes[lock] = std::move(paste);
		return reports;
	}

	/** The server read a range of a file. */
	[[nodiscard]] Reports read(std::uint32_t lock, std::size_t index, std::uint64_t offset,
	                           std::uint64_t length, const std::string& name, Clock::time_point now)
	{
		const auto found = _pastes.find(lock);
		if (found == _pastes.end() || index >= found->second.files.size() || found->second.cancelled)
			return {};
		auto& paste = found->second;
		auto& file = paste.files[index];
		const auto reached = std::max(file.reached, std::min(file.size, offset + length));
		auto& progress = paste.progress;
		progress.completedBytes += reached - file.reached;
		if (reached == file.size && file.reached < file.size)
			paste.finished++;
		file.reached = reached;
		progress.fileIndex = std::min(paste.finished + 1, progress.fileCount.value_or(0));
		progress.fileName = name;

		if (paste.finished == progress.fileCount.value_or(0))
			return end(found, SdlClipPhase::Finished);
		if (now - paste.started < quietTime ||
		    (progress.sequence > 0 && now - paste.reported < reportInterval))
			return {};
		paste.reported = now;
		progress.sequence++;
		return { { paste.id, progress } };
	}

	/** Stops a reported paste: the server may no longer read its files. Ends its reports. */
	[[nodiscard]] Reports cancel(const std::string& id)
	{
		for (auto& [lock, paste] : _pastes)
		{
			if (paste.id != id || paste.cancelled)
				continue;
			paste.cancelled = true;
			paste.progress.phase = SdlClipPhase::Cancelled;
			paste.progress.sequence++;
			return { { paste.id, paste.progress } };
		}
		return {};
	}

	/** Whether the server may read. It may not go on with a cancelled paste, including the files
	 * it has not started yet, but it can paste the same files again. */
	[[nodiscard]] bool allows(std::uint32_t lock, std::size_t index, std::uint64_t offset) const
	{
		const auto found = _pastes.find(lock);
		return found == _pastes.end() || !found->second.cancelled || !follows(lock, index, offset);
	}

	/** The server released the files. */
	[[nodiscard]] Reports stop(std::uint32_t lock)
	{
		const auto found = _pastes.find(lock);
		return (found == _pastes.end()) ? Reports{} : end(found, SdlClipPhase::Cancelled);
	}

	/** The copied files are not announced to the server. It asks for their list again and again,
	 * and listing them can take seconds, so this stands until the next copy. */
	[[nodiscard]] Reports refuse(SdlClipFailure failure, const std::string& name)
	{
		if (_refused)
			return {};
		_refused = true;
		SdlClipProgress progress;
		progress.sequence = 1;
		progress.phase = SdlClipPhase::Failed;
		progress.failure = failure;
		progress.fileName = name;
		return { { "upload-" + std::to_string(++_lastId), progress } };
	}

	[[nodiscard]] bool refused() const
	{
		return _refused;
	}

	/** Something else was copied, or the same files again. */
	void copied()
	{
		_refused = false;
	}

	/** The channel is gone. Its launcher ends the reported pastes itself. */
	void disconnect()
	{
		_pastes.clear();
		_refused = false;
	}

  private:
	struct File
	{
		std::uint64_t size = 0;
		std::uint64_t reached = 0;
	};
	struct Paste
	{
		std::string id;
		std::vector<File> files;
		std::size_t finished = 0;
		SdlClipProgress progress;
		bool cancelled = false; /* kept to refuse the rest of its reads */
		Clock::time_point started;
		Clock::time_point reported;
	};

	Reports end(std::map<std::uint32_t, Paste>::iterator found, SdlClipPhase phase)
	{
		auto paste = std::move(found->second);
		_pastes.erase(found);
		if (paste.progress.sequence == 0 || paste.cancelled)
			return {}; /* never reported, or its end already was */
		paste.progress.phase = phase;
		paste.progress.sequence++;
		return { { paste.id, paste.progress } };
	}

	std::map<std::uint32_t, Paste> _pastes; /* by clipboard data lock */
	std::uint64_t _lastId = 0;
	bool _refused = false;
};
