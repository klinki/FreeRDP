/* SPDX-License-Identifier: Apache-2.0 */
#include "../sdl_clip_upload.hpp"

#include <cstdlib>
#include <iostream>

#define check(condition) check_(condition, #condition, __LINE__)
static void check_(bool result, const char* text, int line)
{
	if (result)
		return;
	std::cerr << "line " << line << ": " << text << std::endl;
	std::abort();
}

using namespace std::chrono_literals;

int main()
{
	const SdlClipUpload::Clock::time_point start{};
	{
		// A folder, two files and an empty one. Reports start after a second.
		SdlClipUpload upload;
		check(!upload.follows(1, 1, 0));
		check(upload.begin(1, { 0, 100, 50, 0 }, start).empty());
		check(upload.follows(1, 1, 0));
		check(upload.read(1, 1, 0, 40, "a", start).empty());
		check(upload.follows(1, 1, 40));
		auto reports = upload.read(1, 1, 40, 20, "a", start + 1s);
		check(reports.size() == 1);
		auto progress = reports[0].progress;
		check(progress.phase == SdlClipPhase::Copying && progress.sequence == 1);
		check(progress.completedBytes == 60 && progress.totalBytes == 150);
		check(progress.fileIndex == 1 && progress.fileCount == 2 && progress.fileName == "a");
		// At most four reports per second, and a repeated read counts once.
		check(upload.read(1, 1, 40, 20, "a", start + 1100ms).empty());
		reports = upload.read(1, 1, 60, 1000, "a", start + 1300ms);
		check(reports.size() == 1 && reports[0].progress.completedBytes == 100);
		check(reports[0].progress.fileIndex == 2);
		// The end is always reported.
		const auto id = reports[0].id;
		reports = upload.read(1, 2, 0, 50, "b", start + 1301ms);
		check(reports.size() == 1 && reports[0].id == id);
		check(reports[0].progress.phase == SdlClipPhase::Finished);
		check(reports[0].progress.completedBytes == 150 && reports[0].progress.sequence == 3);
		check(upload.stop(1).empty());

		// Pasting the same files again is a new paste.
		check(!upload.follows(1, 1, 0));
		check(upload.begin(1, { 0, 100, 50, 0 }, start + 2s).empty());
		reports = upload.read(1, 1, 0, 10, "a", start + 4s);
		check(reports.size() == 1 && reports[0].id != id && reports[0].progress.sequence == 1);
		// So is starting over after a cancel that Windows did not report.
		check(upload.follows(1, 1, 10));
		check(!upload.follows(1, 1, 0));
		reports = upload.begin(1, { 0, 100, 50, 0 }, start + 5s);
		check(reports.size() == 1 && reports[0].progress.phase == SdlClipPhase::Cancelled);
	}
	{
		// Short pastes are never reported, and two pastes do not disturb each other.
		SdlClipUpload upload;
		check(upload.begin(1, { 10 }, start).empty());
		check(upload.read(1, 0, 0, 10, "a", start + 10ms).empty());
		check(upload.begin(2, { 10 }, start).empty());
		check(upload.begin(3, { 20 }, start).empty());
		const auto second = upload.read(2, 0, 0, 5, "a", start + 2s);
		const auto third = upload.read(3, 0, 0, 5, "b", start + 2s);
		check(second.size() == 1 && third.size() == 1 && second[0].id != third[0].id);
		// Releasing the files before the end means that the paste was cancelled.
		const auto stopped = upload.stop(2);
		check(stopped.size() == 1 && stopped[0].progress.phase == SdlClipPhase::Cancelled);
		check(upload.follows(3, 0, 5));
		upload.disconnect();
		check(!upload.follows(3, 0, 5));
		// Reads of unknown files are ignored.
		check(upload.read(9, 0, 0, 5, "x", start).empty());
		check(upload.begin(4, { 10 }, start).empty());
		check(upload.read(4, 7, 0, 5, "x", start).empty());
	}
	{
		// A cancel ends the reports and refuses the rest of the paste, also its other files.
		SdlClipUpload upload;
		check(upload.begin(1, { 100, 50 }, start).empty());
		auto reports = upload.read(1, 0, 0, 40, "a", start + 2s);
		check(reports.size() == 1 && upload.allows(1, 0, 40));
		const auto id = reports[0].id;
		check(upload.cancel("upload-9").empty() && upload.allows(1, 0, 40));
		reports = upload.cancel(id);
		check(reports.size() == 1 && reports[0].id == id && reports[0].progress.sequence == 2);
		check(reports[0].progress.phase == SdlClipPhase::Cancelled);
		check(reports[0].progress.completedBytes == 40);
		check(!upload.allows(1, 0, 40) && !upload.allows(1, 1, 0));
		// A read that was already answered, and a second cancel, say nothing more.
		check(upload.read(1, 0, 40, 40, "a", start + 3s).empty());
		check(upload.cancel(id).empty());
		// Other pastes go on, and so does a new paste of the same files.
		check(upload.allows(2, 0, 0));
		check(upload.allows(1, 0, 0) && !upload.follows(1, 0, 0));
		check(upload.begin(1, { 100, 50 }, start + 4s).empty());
		check(upload.allows(1, 0, 40) && upload.allows(1, 1, 0));
		reports = upload.read(1, 0, 0, 40, "a", start + 6s);
		check(reports.size() == 1 && reports[0].id != id);
		check(upload.cancel(reports[0].id).size() == 1);
		check(upload.stop(1).empty() && upload.allows(1, 0, 40));
	}
	{
		// A refused copy is reported once, until the next copy.
		SdlClipUpload upload;
		check(!upload.refused());
		auto reports = upload.refuse(SdlClipFailure::InvalidName, "a\\b");
		check(reports.size() == 1 && upload.refused());
		const auto id = reports[0].id;
		const auto& progress = reports[0].progress;
		check(progress.phase == SdlClipPhase::Failed && progress.sequence == 1);
		check(progress.failure == SdlClipFailure::InvalidName && progress.fileName == "a\\b");
		check(upload.refuse(SdlClipFailure::InvalidName, "a\\b").empty());
		upload.copied();
		check(!upload.refused());
		reports = upload.refuse(SdlClipFailure::TooManyFiles, "");
		check(reports.size() == 1 && reports[0].id != id);
		upload.disconnect();
		check(!upload.refused());
	}
	return 0;
}
