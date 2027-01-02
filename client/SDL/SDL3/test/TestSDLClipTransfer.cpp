/* SPDX-License-Identifier: Apache-2.0 */
#include "../sdl_clip_transfer.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include <winpr/string.h>

static void check(bool result, const char* what, int line)
{
	if (!result)
	{
		(void)fprintf(stderr, "check failed at line %d: %s\n", line, what);
		std::abort();
	}
}
#define CHECK(x) check((x), #x, __LINE__)

static FILEDESCRIPTORW descriptor(const char* name, bool directory,
                                  std::optional<std::uint64_t> size = std::nullopt)
{
	FILEDESCRIPTORW d = {};
	(void)ConvertUtf8ToWChar(name, d.cFileName, ARRAYSIZE(d.cFileName));
	d.dwFlags = FD_ATTRIBUTES | FD_WRITESTIME;
	d.dwFileAttributes = directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
	/* 2020-01-01T00:00:00Z */
	const std::uint64_t time = 116444736000000000ull + 1577836800ull * 10000000ull;
	d.ftLastWriteTime.dwLowDateTime = static_cast<DWORD>(time & 0xffffffff);
	d.ftLastWriteTime.dwHighDateTime = static_cast<DWORD>(time >> 32);
	if (size)
	{
		d.dwFlags |= FD_FILESIZE;
		d.nFileSizeLow = static_cast<DWORD>(*size & 0xffffffff);
		d.nFileSizeHigh = static_cast<DWORD>(*size >> 32);
	}
	return d;
}

class FakeSource : public SdlClipSource
{
  public:
	std::map<std::uint32_t, std::string> contents;
	std::map<std::uint32_t, Status> failRead;
	std::atomic<bool>* cancelAfterFirstRead = nullptr;
	unsigned sizeCalls = 0;
	unsigned reads = 0;

	Status size(std::uint32_t listIndex, std::uint64_t& size) override
	{
		sizeCalls++;
		size = contents.at(listIndex).size();
		return Status::Ok;
	}

	Status read(std::uint32_t listIndex, std::uint64_t offset, std::uint32_t length,
	            std::vector<std::uint8_t>& data) override
	{
		if (cancelAfterFirstRead && reads == 1)
		{
			*cancelAfterFirstRead = true;
			return Status::Cancelled;
		}
		reads++;
		if (const auto fail = failRead.find(listIndex); fail != failRead.end())
			return fail->second;
		const auto& content = contents.at(listIndex);
		const auto end = std::min<std::uint64_t>(content.size(), offset + length);
		data.assign(content.begin() + static_cast<std::ptrdiff_t>(offset),
		            content.begin() + static_cast<std::ptrdiff_t>(end));
		return Status::Ok;
	}
};

static std::string makeTemporaryDirectory()
{
	char path[] = "/tmp/TestSDLClipTransfer.XXXXXX";
	CHECK(mkdtemp(path) != nullptr);
	char resolved[PATH_MAX] = {};
	CHECK(realpath(path, resolved) != nullptr); /* /tmp is a symbolic link */
	return resolved;
}

static std::string readFile(const std::string& path)
{
	std::ifstream in(path, std::ios::binary);
	std::stringstream s;
	s << in.rdbuf();
	return s.str();
}

static bool exists(const std::string& path)
{
	struct stat st = {};
	return lstat(path.c_str(), &st) == 0;
}

static bool hasTemporaryFiles(const std::string& directory)
{
	DIR* dir = opendir(directory.c_str());
	CHECK(dir != nullptr);
	bool found = false;
	while (auto entry = readdir(dir))
	{
		const std::string name = entry->d_name;
		if (name == "." || name == "..")
			continue;
		if (name.rfind(".sheltie-", 0) == 0)
			found = true;
		if (entry->d_type == DT_DIR && hasTemporaryFiles(directory + "/" + name))
			found = true;
	}
	closedir(dir);
	return found;
}

static void removeTree(const std::string& path)
{
	const std::string command = "/bin/rm -rf '" + path + "'";
	CHECK(system(command.c_str()) == 0);
}

static void testFileList()
{
	const FILEDESCRIPTORW files[] = { descriptor("Photos", true),
		                              descriptor("Photos\\a.jpg", false, 10),
		                              descriptor("b.bin", false, 20) };
	SdlClipFileList list;
	CHECK(SdlClipFileList::fromDescriptors(files, ARRAYSIZE(files), list));
	CHECK(list.files.size() == 3);
	CHECK(list.files[1].path == "Photos/a.jpg");
	CHECK(list.files[0].directory);
	CHECK(list.topLevelCount == 2);
	CHECK(list.fileCount == 2);
	CHECK(list.totalBytes == 30u);
	CHECK(list.files[2].modified == 1577836800);
	CHECK(list.smallEnoughForFinder());

	const FILEDESCRIPTORW large[] = { descriptor("big.iso", false,
		                                         SdlClipFileList::finderByteLimit + 1) };
	CHECK(SdlClipFileList::fromDescriptors(large, ARRAYSIZE(large), list));
	CHECK(!list.smallEnoughForFinder());

	const FILEDESCRIPTORW unknown[] = { descriptor("stream.bin", false) };
	CHECK(SdlClipFileList::fromDescriptors(unknown, ARRAYSIZE(unknown), list));
	CHECK(!list.totalBytes);
	CHECK(!list.smallEnoughForFinder());

	/* A size of -1 means unknown, and impossible totals are not reported. */
	const FILEDESCRIPTORW impossible[] = { descriptor("a", false, UINT64_MAX),
		                                   descriptor("b", false, INT64_MAX),
		                                   descriptor("c", false, 1) };
	CHECK(SdlClipFileList::fromDescriptors(impossible, ARRAYSIZE(impossible), list));
	CHECK(!list.files[0].size && list.files[1].size == static_cast<std::uint64_t>(INT64_MAX));
	CHECK(!list.totalBytes);
	CHECK(!list.select({ 1, 2 })->totalBytes);

	for (const char* name : { "..\\evil", "a\\..\\b", "a\\\\b", "a/b", "a\x01" "b", "." })
	{
		const FILEDESCRIPTORW unsafe[] = { descriptor(name, false, 1) };
		CHECK(!SdlClipFileList::fromDescriptors(unsafe, ARRAYSIZE(unsafe), list));
	}
}

/* A numbered name must not take the name of another copied file. */
static void testSameNames()
{
	const auto root = makeTemporaryDirectory();
	const FILEDESCRIPTORW files[] = { descriptor("Report.pdf", false, 3),
		                              descriptor("Report.pdf", false, 3),
		                              descriptor("report (2).pdf", false, 3),
		                              descriptor("Report.pdf", false, 3) };
	SdlClipFileList list;
	CHECK(SdlClipFileList::fromDescriptors(files, ARRAYSIZE(files), list));

	FakeSource source;
	source.contents[0] = "one";
	source.contents[1] = "two";
	source.contents[2] = "own";
	source.contents[3] = "six";
	std::atomic<bool> cancelled{ false };
	SdlClipTransfer transfer(list, SdlClipTransfer::openDestination(root), source,
	                         [](const SdlClipProgress&) {}, cancelled);
	CHECK(transfer.run().phase == SdlClipPhase::Finished);
	CHECK(readFile(root + "/Report.pdf") == "one");
	CHECK(readFile(root + "/Report (3).pdf") == "two");
	CHECK(readFile(root + "/report (2).pdf") == "own");
	CHECK(readFile(root + "/Report (4).pdf") == "six");
	removeTree(root);
}

static void testTransfer()
{
	const auto root = makeTemporaryDirectory();
	CHECK(mkdir((root + "/Photos").c_str(), 0700) == 0);
	{
		std::ofstream existing(root + "/b.bin");
		existing << "keep";
	}

	const FILEDESCRIPTORW files[] = { descriptor("Photos", true),
		                              descriptor("Photos\\Trip", true),
		                              descriptor("Photos\\Trip\\a.jpg", false, 3),
		                              descriptor("b.bin", false) };
	SdlClipFileList list;
	CHECK(SdlClipFileList::fromDescriptors(files, ARRAYSIZE(files), list));

	FakeSource source;
	source.contents[2] = "abc";
	source.contents[3] = std::string(2 * SdlClipTransfer::chunkSize + 17, 'x');

	std::atomic<bool> cancelled{ false };
	std::vector<SdlClipProgress> reports;
	SdlClipTransfer transfer(list, SdlClipTransfer::openDestination(root), source,
	                         [&](const SdlClipProgress& p) { reports.push_back(p); }, cancelled);
	const auto result = transfer.run();

	CHECK(result.phase == SdlClipPhase::Finished);
	CHECK(source.sizeCalls == 1);
	CHECK(result.totalBytes == 3 + source.contents[3].size());
	CHECK(result.completedBytes == *result.totalBytes);
	CHECK(result.fileCount == 2u);
	CHECK(result.fileIndex == 2u);
	CHECK(readFile(root + "/Photos (2)/Trip/a.jpg") == "abc");
	CHECK(readFile(root + "/b (2).bin") == source.contents[3]);
	CHECK(readFile(root + "/b.bin") == "keep");
	CHECK(!hasTemporaryFiles(root));

	struct stat st = {};
	CHECK(stat((root + "/b (2).bin").c_str(), &st) == 0);
	CHECK(st.st_mtimespec.tv_sec == 1577836800);

	CHECK(!reports.empty());
	CHECK(reports.front().phase == SdlClipPhase::Preparing);
	for (std::size_t x = 1; x < reports.size(); x++)
	{
		CHECK(reports[x].sequence > reports[x - 1].sequence);
		CHECK(reports[x].completedBytes >= reports[x - 1].completedBytes);
		CHECK(!reports[x - 1].terminal());
	}
	CHECK(reports.back().terminal());
	removeTree(root);
}

static void testCancelAndFailure()
{
	const auto root = makeTemporaryDirectory();
	const FILEDESCRIPTORW files[] = { descriptor("one.bin", false, 10),
		                              descriptor("two.bin", false,
		                                         3ull * SdlClipTransfer::chunkSize) };
	SdlClipFileList list;
	CHECK(SdlClipFileList::fromDescriptors(files, ARRAYSIZE(files), list));

	{
		FakeSource source;
		source.contents[0] = std::string(10, '1');
		source.contents[1] = std::string(3 * SdlClipTransfer::chunkSize, '2');
		std::atomic<bool> cancelled{ false };
		source.cancelAfterFirstRead = &cancelled;
		SdlClipTransfer transfer(list, SdlClipTransfer::openDestination(root), source, {},
		                         cancelled);
		const auto result = transfer.run();
		CHECK(result.phase == SdlClipPhase::Cancelled);
		CHECK(result.failure == SdlClipFailure::None);
		CHECK(transfer.summary() == "cancelled, file 2 of 2, 10 of 3145738 bytes");
		CHECK(exists(root + "/one.bin"));  /* complete files are kept */
		CHECK(!exists(root + "/two.bin")); /* the incomplete one is removed */
		CHECK(!hasTemporaryFiles(root));
	}
	{
		FakeSource source;
		source.contents[0] = std::string(10, '1');
		source.failRead[1] = SdlClipSource::Status::TimedOut;
		std::atomic<bool> cancelled{ false };
		SdlClipTransfer transfer(list, SdlClipTransfer::openDestination(root), source, {},
		                         cancelled);
		const auto result = transfer.run();
		CHECK(result.phase == SdlClipPhase::Failed);
		CHECK(result.failure == SdlClipFailure::TimedOut);
		CHECK(transfer.summary() ==
		      "failed (timedOut) while reading a file, file 2 of 2, 10 of 3145738 bytes");
		CHECK(exists(root + "/one (2).bin"));
		CHECK(!exists(root + "/two.bin"));
		CHECK(!hasTemporaryFiles(root));
	}
	{
		FakeSource source;
		source.failRead[0] = SdlClipSource::Status::Changed;
		std::atomic<bool> cancelled{ false };
		SdlClipTransfer transfer(list, SdlClipTransfer::openDestination(root), source, {},
		                         cancelled);
		CHECK(transfer.run().failure == SdlClipFailure::SourceChanged);
	}
	removeTree(root);
}

static void testDestination()
{
	const auto root = makeTemporaryDirectory();
	CHECK(mkdir((root + "/real").c_str(), 0700) == 0);
	CHECK(symlink((root + "/real").c_str(), (root + "/link").c_str()) == 0);

	const int fd = SdlClipTransfer::openDestination(root + "/real");
	CHECK(fd >= 0);
	close(fd);
	CHECK(SdlClipTransfer::openDestination(root + "/link") < 0);
	CHECK(SdlClipTransfer::openDestination(root + "/link/") < 0);
	CHECK(SdlClipTransfer::openDestination(root + "/real/../real") < 0);
	CHECK(SdlClipTransfer::openDestination("relative/path") < 0);
	CHECK(SdlClipTransfer::openDestination(root + "/missing") < 0);

	SdlClipFileList list;
	FakeSource source;
	std::atomic<bool> cancelled{ false };
	const int missing = SdlClipTransfer::openDestination(root + "/missing");
	const int error = errno;
	SdlClipTransfer transfer(list, missing, source, {}, cancelled, error);
	CHECK(transfer.run().failure == SdlClipFailure::Destination);
	CHECK(transfer.summary() == "failed (destination) while opening the destination folder: "
	                            "No such file or directory, 0 bytes");

	/* A folder that cannot be written. The summary names neither it nor the file. */
	const FILEDESCRIPTORW files[] = { descriptor("secret.bin", false, 3) };
	CHECK(SdlClipFileList::fromDescriptors(files, ARRAYSIZE(files), list));
	source.contents[0] = "abc";
	CHECK(chmod((root + "/real").c_str(), 0500) == 0);
	SdlClipTransfer denied(list, SdlClipTransfer::openDestination(root + "/real"), source, {},
	                       cancelled);
	CHECK(denied.run().failure == SdlClipFailure::Destination);
	CHECK(denied.summary() == "failed (destination) while creating a file: Permission denied, "
	                          "file 1 of 1, 0 of 3 bytes");
	CHECK(chmod((root + "/real").c_str(), 0700) == 0);
	removeTree(root);
}

static void testSingleFile()
{
	SdlClipFileList list;
	SdlClipFile folder;
	folder.path = "folder";
	folder.directory = true;
	SdlClipFile file;
	file.path = "folder/sub/b.bin";
	file.size = 7;
	file.listIndex = 1;
	list.files = { folder, file };
	list.topLevelCount = 1;
	list.fileCount = 1;

	CHECK(!list.single(0)); /* a folder */
	CHECK(!list.single(2));
	const auto single = list.single(1);
	CHECK(single && single->files.size() == 1);
	CHECK(single->files.front().path == "b.bin");
	CHECK(single->files.front().listIndex == 1); /* still the server's index */
	CHECK(single->topLevelCount == 1 && single->fileCount == 1);
	CHECK(single->totalBytes && *single->totalBytes == 7);

	list.files[1].size.reset();
	CHECK(!list.single(1)->totalBytes);
}

static void testSelection()
{
	const std::vector<std::pair<std::string, bool>> entries = {
		{ "a.zip", false }, { "folder", true }, { "folder/b.bin", false }, { "c.rar", false }
	};
	SdlClipFileList list;
	for (const auto& [path, directory] : entries)
	{
		SdlClipFile file;
		file.path = path;
		file.directory = directory;
		file.listIndex = static_cast<std::uint32_t>(list.files.size());
		if (!directory)
			file.size = 10 + list.files.size();
		list.files.push_back(file);
	}

	CHECK(!list.select({}));
	CHECK(!list.select(std::vector<std::uint64_t>{ 4 }));
	const auto one = list.select({ 0 });
	CHECK(one && one->files.size() == 1 && one->fileCount == 1 && one->topLevelCount == 1);
	CHECK(one->totalBytes && *one->totalBytes == 10);

	/* In the order of the list, each once, and below their folders. */
	const auto several = list.select({ 3, 2, 1, 3 });
	CHECK(several && several->files.size() == 3);
	CHECK(several->files[0].path == "folder" && several->files[1].path == "folder/b.bin");
	CHECK(several->files[2].path == "c.rar" && several->files[2].listIndex == 3);
	CHECK(several->fileCount == 2 && several->topLevelCount == 2);
	CHECK(several->totalBytes && *several->totalBytes == 25);

	list.files[3].size.reset();
	const std::vector<std::uint64_t> unknown = { 2, 3 };
	CHECK(!list.select(unknown)->totalBytes);
	CHECK(list.select({ 2 })->totalBytes.has_value());
}

/* Entries of one folder share names. Only a case-sensitive folder can look like this. */
static void testNestedNames()
{
	const auto root = makeTemporaryDirectory();
	const FILEDESCRIPTORW files[] = { descriptor("Dir", true),
		                              descriptor("Dir\\a", false, 3),
		                              descriptor("Dir\\a", false, 3),
		                              descriptor("Dir\\a (2)", false, 3),
		                              descriptor("Dir\\a", true),
		                              descriptor("Dir\\a\\in.txt", false, 3),
		                              descriptor("a", false, 3) };
	SdlClipFileList list;
	CHECK(SdlClipFileList::fromDescriptors(files, ARRAYSIZE(files), list));
	CHECK(list.hasSameNames());

	FakeSource source;
	source.contents[1] = "one";
	source.contents[2] = "two";
	source.contents[3] = "own";
	source.contents[5] = "sub";
	source.contents[6] = "top";
	std::atomic<bool> cancelled{ false };
	SdlClipTransfer transfer(list, SdlClipTransfer::openDestination(root), source,
	                         [](const SdlClipProgress&) {}, cancelled);
	CHECK(transfer.run().phase == SdlClipPhase::Finished);
	CHECK(readFile(root + "/Dir/a") == "one");
	CHECK(readFile(root + "/Dir/a (3)") == "two");
	CHECK(readFile(root + "/Dir/a (2)") == "own");
	CHECK(readFile(root + "/Dir/a (4)/in.txt") == "sub");
	CHECK(readFile(root + "/a") == "top");
	removeTree(root);
}

/* A program may list what is in a folder without the folder. */
static void testImpliedFolders()
{
	const FILEDESCRIPTORW files[] = { descriptor("implied\\a", false, 3),
		                              descriptor("implied\\b\\c", false, 3),
		                              descriptor("listed", true),
		                              descriptor("listed\\d", false, 3),
		                              descriptor("e", false, 3) };
	SdlClipFileList list;
	CHECK(SdlClipFileList::fromDescriptors(files, ARRAYSIZE(files), list));
	CHECK(list.topLevelCount == 3 && list.fileCount == 4);
	CHECK(!list.hasSameNames());

	const FILEDESCRIPTORW same[] = { descriptor("Report.pdf", false, 3),
		                             descriptor("report.PDF", false, 3) };
	CHECK(SdlClipFileList::fromDescriptors(same, ARRAYSIZE(same), list));
	CHECK(list.hasSameNames());
#if defined(__APPLE__)
	/* "é" as one character and as two, and another case. */
	const FILEDESCRIPTORW accents[] = { descriptor("R\xc3\xa9sum\xc3\xa9.pdf", false, 3),
		                                descriptor("re\xcc\x81sume\xcc\x81.pdf", false, 3) };
	CHECK(SdlClipFileList::fromDescriptors(accents, ARRAYSIZE(accents), list));
	CHECK(list.hasSameNames());
	const FILEDESCRIPTORW cases[] = { descriptor("\xc5\x98" "eka", false, 3),
		                              descriptor("\xc5\x99" "EKA", false, 3) };
	CHECK(SdlClipFileList::fromDescriptors(cases, ARRAYSIZE(cases), list));
	CHECK(list.hasSameNames());
#endif
	const FILEDESCRIPTORW unlike[] = { descriptor("re\xcc\x81sume.pdf", false, 3),
		                               descriptor("resume.pdf", false, 3) };
	CHECK(SdlClipFileList::fromDescriptors(unlike, ARRAYSIZE(unlike), list));
	CHECK(!list.hasSameNames());
}

/* Cancel during the last read must not leave the file behind. */
static void testCancelDuringLastRead()
{
	const auto root = makeTemporaryDirectory();
	const FILEDESCRIPTORW files[] = { descriptor("a", false, 3) };
	SdlClipFileList list;
	CHECK(SdlClipFileList::fromDescriptors(files, ARRAYSIZE(files), list));

	std::atomic<bool> cancelled{ false };
	struct CancellingSource : FakeSource
	{
		std::atomic<bool>* cancelled = nullptr;
		Status read(std::uint32_t listIndex, std::uint64_t offset, std::uint32_t length,
		            std::vector<std::uint8_t>& data) override
		{
			*cancelled = true;
			return FakeSource::read(listIndex, offset, length, data);
		}
	} source;
	source.contents[0] = "abc";
	source.cancelled = &cancelled;
	SdlClipTransfer transfer(list, SdlClipTransfer::openDestination(root), source,
	                         [](const SdlClipProgress&) {}, cancelled);
	CHECK(transfer.run().phase == SdlClipPhase::Cancelled);
	CHECK(access((root + "/a").c_str(), F_OK) != 0);
	CHECK(rmdir(root.c_str()) == 0); /* nothing is left */
}

int main()
{
	testFileList();
	testSingleFile();
	testSelection();
	testSameNames();
	testNestedNames();
	testImpliedFolders();
	testCancelDuringLastRead();
	testTransfer();
	testCancelAndFailure();
	testDestination();
	return EXIT_SUCCESS;
}
