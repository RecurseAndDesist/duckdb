#include "catch.hpp"
#include "bound_file_system.hpp"
#include "duckdb/common/base_file_system.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/virtual_file_system.hpp"
#include "duckdb/storage/external_file_cache/caching_file_system_wrapper.hpp"
#include "test_exception_matcher.hpp"
#include "test_helpers.hpp"

#if (!defined(_WIN32) && !defined(WIN32))
#define TEST_COPY_HAVE_LINKS
#include <unistd.h>
#endif

using namespace duckdb;

namespace {

//! A file system that copies the way a file system without a copy of its own does: BaseFileSystem's read and write
class StreamCopyFileSystem : public LocalFileSystem {
public:
	void CopyFile(Context &context, const string &source, const string &target) override {
		BaseFileSystem::CopyFile(context, source, target);
	}
};

//! Fails the write that takes a file past a number of bytes, and counts the writes it was asked to abort
class FailingWriteFileSystem : public StreamCopyFileSystem {
public:
	int64_t Write(FileHandle &handle, void *buffer, int64_t nr_bytes) override {
		if (written + NumericCast<idx_t>(nr_bytes) > fail_after) {
			throw IOException("injected write failure");
		}
		written += NumericCast<idx_t>(nr_bytes);
		return LocalFileSystem::Write(handle, buffer, nr_bytes);
	}
	void AbortFileWrite(FileHandle &handle) override {
		aborted_writes++;
		LocalFileSystem::AbortFileWrite(handle);
	}

public:
	idx_t fail_after = 0;
	idx_t written = 0;
	idx_t aborted_writes = 0;
};

//! A sub-system for the paths that hold its marker, which counts the copies it is asked for
class CountingCopyFileSystem : public LocalFileSystem {
public:
	explicit CountingCopyFileSystem(string marker_p) : marker(std::move(marker_p)) {
	}

	string GetName() const override {
		return "CountingCopyFileSystem";
	}
	bool CanHandleFile(const string &path) override {
		return StringUtil::Contains(path, marker);
	}
	void CopyFile(Context &context, const string &source, const string &target) override {
		single_copies++;
		LocalFileSystem::CopyFile(context, source, target);
	}
	void CopyFiles(Context &context, const vector<FileCopy> &copies) override {
		bulk_sizes.push_back(copies.size());
		for (auto &copy : copies) {
			LocalFileSystem::CopyFile(context, copy.source, copy.target);
		}
	}

public:
	string marker;
	idx_t single_copies = 0;
	vector<idx_t> bulk_sizes;
};

class CopyTestFileSystem : public FileSystem {
public:
	CopyTestFileSystem(VirtualFileSystem &file_system_p, Context &context_p)
	    : file_system(file_system_p), context(context_p) {
	}

private:
	VirtualFileSystem &GetFileSystem() const override {
		return file_system;
	}
	Context &GetContext() const override {
		return context;
	}

private:
	VirtualFileSystem &file_system;
	Context &context;
};

string CopyTestContents(idx_t size, idx_t seed) {
	string result(size, '\0');
	for (idx_t i = 0; i < size; i++) {
		result[i] = static_cast<char>((i * 31 + seed * 7 + (i >> 9)) % 251);
	}
	return result;
}

void WriteCopyTestFile(FileSystem &fs, const string &path, const string &contents,
                       FileOpenFlags extra_flags = FileOpenFlags()) {
	auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW | extra_flags);
	if (!contents.empty()) {
		handle->Write((void *)contents.data(), contents.size());
	}
	handle->Close();
}

string ReadCopyTestFile(FileSystem &fs, const string &path) {
	auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
	string result(handle->GetFileSize(), '\0');
	if (!result.empty()) {
		handle->Read((void *)result.data(), result.size(), 0);
	}
	return result;
}

string CopyTestDirectory(const string &name) {
	auto &fs = TestLocalFileSystem();
	auto directory = TestCreatePath(name);
	if (fs.DirectoryExists(directory)) {
		fs.RemoveDirectory(directory);
	}
	fs.CreateDirectory(directory);
	return directory;
}

//! The sizes around the buffer of the read and write copy (1 MiB), and an empty file
const vector<idx_t> COPY_TEST_SIZES {0, 1, 4096, (1ULL << 20) - 1, 1ULL << 20, (1ULL << 20) + 17, 3 * (1ULL << 20) + 5};

void CheckCopiesFiles(FileSystem &fs, const string &directory) {
	auto &local = TestLocalFileSystem();
	idx_t seed = 0;
	for (auto size : COPY_TEST_SIZES) {
		auto source = local.JoinPath(directory, "source_" + to_string(size));
		auto target = local.JoinPath(directory, "target_" + to_string(size));
		auto contents = CopyTestContents(size, seed++);
		WriteCopyTestFile(local, source, contents);

		// a new target
		fs.CopyFile(source, target);
		REQUIRE(ReadCopyTestFile(local, target) == contents);
		REQUIRE(ReadCopyTestFile(local, source) == contents);

		// a target that exists is replaced, also by a shorter file
		auto replaced = local.JoinPath(directory, "replaced_" + to_string(size));
		WriteCopyTestFile(local, replaced, CopyTestContents(size + 1000, seed++));
		fs.CopyFile(source, replaced);
		REQUIRE(ReadCopyTestFile(local, replaced) == contents);
		REQUIRE(ReadCopyTestFile(local, source) == contents);
	}
}

void CheckRefusedCopies(FileSystem &fs, const string &directory, const string &same_file_error) {
	auto &local = TestLocalFileSystem();
	auto source = local.JoinPath(directory, "source");
	auto target = local.JoinPath(directory, "target");
	auto missing = local.JoinPath(directory, "missing");
	auto contents = CopyTestContents(5000, 1);
	auto earlier = CopyTestContents(700, 2);
	WriteCopyTestFile(local, source, contents);

	// a source that does not exist: nothing is created, and a target that exists keeps its contents
	REQUIRE_THROWS_MATCHES(fs.CopyFile(missing, target), std::exception,
	                       ExceptionMatches(ExceptionType::IO, Catch::Contains("Cannot open file")));
	REQUIRE(!local.FileExists(target));
	WriteCopyTestFile(local, target, earlier);
	REQUIRE_THROWS_MATCHES(fs.CopyFile(missing, target), std::exception,
	                       ExceptionMatches(ExceptionType::IO, Catch::Contains("Cannot open file")));
	REQUIRE(ReadCopyTestFile(local, target) == earlier);

	// a file is not copied onto itself
	REQUIRE_THROWS_MATCHES(fs.CopyFile(source, source), std::exception,
	                       ExceptionMatches(ExceptionType::IO, Catch::Contains(same_file_error)));
	REQUIRE(ReadCopyTestFile(local, source) == contents);
}

} // namespace

TEST_CASE("CopyFile copies a local file and leaves the source", "[file_system]") {
	auto directory = CopyTestDirectory("copy_file_local");
	CheckCopiesFiles(TestLocalFileSystem(), directory);
	TestLocalFileSystem().RemoveDirectory(directory);
}

TEST_CASE("CopyFile of a file system without a copy of its own reads and writes the file", "[file_system]") {
	auto directory = CopyTestDirectory("copy_file_stream");
	StreamCopyFileSystem stream_fs;
	BoundFileSystem fs(stream_fs, TestServicesContext());
	CheckCopiesFiles(fs, directory);
	TestLocalFileSystem().RemoveDirectory(directory);
}

TEST_CASE("CopyFile refuses a missing source and a copy onto itself", "[file_system]") {
	auto directory = CopyTestDirectory("copy_file_refused");
	auto &local = TestLocalFileSystem();
	SECTION("local file system") {
		CheckRefusedCopies(local, directory, "they are the same file");
	}
	SECTION("read and write") {
		StreamCopyFileSystem stream_fs;
		BoundFileSystem fs(stream_fs, TestServicesContext());
		CheckRefusedCopies(fs, directory, "onto itself");
	}
	SECTION("a directory is not a source") {
		auto source = local.JoinPath(directory, "source_directory");
		auto target = local.JoinPath(directory, "target");
		auto earlier = CopyTestContents(700, 3);
		local.CreateDirectory(source);
		WriteCopyTestFile(local, target, earlier);
		REQUIRE_THROWS_MATCHES(local.CopyFile(source, target), std::exception,
		                       ExceptionMatches(ExceptionType::IO, Catch::Contains("the source is a directory")));
		REQUIRE(ReadCopyTestFile(local, target) == earlier);
	}
#ifdef TEST_COPY_HAVE_LINKS
	SECTION("two names of one file") {
		// opening the target for writing would empty the source
		auto source = local.JoinPath(directory, "linked_source");
		auto hard_link = local.JoinPath(directory, "hard_link");
		auto symbolic_link = local.JoinPath(directory, "symbolic_link");
		auto contents = CopyTestContents(5000, 4);
		WriteCopyTestFile(local, source, contents);
		REQUIRE(link(source.c_str(), hard_link.c_str()) == 0);
		// the link names its target relative to the directory that holds it
		REQUIRE(symlink("linked_source", symbolic_link.c_str()) == 0);
		auto same_file = ExceptionMatches(ExceptionType::IO, Catch::Contains("they are the same file"));
		REQUIRE_THROWS_MATCHES(local.CopyFile(source, hard_link), std::exception, same_file);
		REQUIRE_THROWS_MATCHES(local.CopyFile(hard_link, source), std::exception, same_file);
		REQUIRE_THROWS_MATCHES(local.CopyFile(source, symbolic_link), std::exception, same_file);
		REQUIRE_THROWS_MATCHES(local.CopyFile(symbolic_link, source), std::exception, same_file);
		REQUIRE(ReadCopyTestFile(local, source) == contents);

		// a link to another file is followed, as a write to it is
		auto other = local.JoinPath(directory, "other");
		auto other_link = local.JoinPath(directory, "other_link");
		WriteCopyTestFile(local, other, CopyTestContents(10, 5));
		REQUIRE(symlink("other", other_link.c_str()) == 0);
		local.CopyFile(source, other_link);
		REQUIRE(ReadCopyTestFile(local, other) == contents);
		local.CopyFile(other_link, hard_link + "_copy");
		REQUIRE(ReadCopyTestFile(local, hard_link + "_copy") == contents);
	}
#endif
	local.RemoveDirectory(directory);
}

TEST_CASE("A copy that fails while it writes aborts the write and leaves no incomplete target", "[file_system]") {
	auto directory = CopyTestDirectory("copy_file_failed_write");
	auto &local = TestLocalFileSystem();
	auto source = local.JoinPath(directory, "source");
	auto target = local.JoinPath(directory, "target");
	// three buffers of the read and write copy: the write of the third one fails
	WriteCopyTestFile(local, source, CopyTestContents(3 * (1ULL << 20), 6));

	FailingWriteFileSystem failing_fs;
	failing_fs.fail_after = 2 * (1ULL << 20);
	BoundFileSystem fs(failing_fs, TestServicesContext());
	auto injected_failure = ExceptionMatches(ExceptionType::IO, Catch::Contains("injected write failure"));
	REQUIRE_THROWS_MATCHES(fs.CopyFile(source, target), std::exception, injected_failure);
	REQUIRE(failing_fs.written == 2 * (1ULL << 20));
	REQUIRE(failing_fs.aborted_writes == 1);
	REQUIRE(!local.FileExists(target));
	REQUIRE(local.FileExists(source));

	// a bulk copy stops at the copy that fails: the copies before it are whole, the ones after it were not started
	auto small = local.JoinPath(directory, "small");
	WriteCopyTestFile(local, small, CopyTestContents(100, 7));
	failing_fs.written = 0;
	failing_fs.aborted_writes = 0;
	vector<FileCopy> copies {{small, small + "_1"}, {source, target}, {small, small + "_2"}};
	REQUIRE_THROWS_MATCHES(fs.CopyFiles(copies), std::exception, injected_failure);
	REQUIRE(ReadCopyTestFile(local, small + "_1") == CopyTestContents(100, 7));
	REQUIRE(!local.FileExists(target));
	REQUIRE(!local.FileExists(small + "_2"));
	REQUIRE(failing_fs.aborted_writes == 1);
	local.RemoveDirectory(directory);
}

TEST_CASE("CopyFiles copies every file of the list", "[file_system]") {
	auto directory = CopyTestDirectory("copy_files_local");
	auto &local = TestLocalFileSystem();
	local.CopyFiles(vector<FileCopy>());

	vector<FileCopy> copies;
	for (idx_t i = 0; i < 20; i++) {
		auto source = local.JoinPath(directory, "source_" + to_string(i));
		WriteCopyTestFile(local, source, CopyTestContents(i * 1000, i));
		copies.push_back({source, local.JoinPath(directory, "target_" + to_string(i))});
	}
	local.CopyFiles(copies);
	for (idx_t i = 0; i < 20; i++) {
		REQUIRE(ReadCopyTestFile(local, copies[i].target) == CopyTestContents(i * 1000, i));
		REQUIRE(ReadCopyTestFile(local, copies[i].source) == CopyTestContents(i * 1000, i));
	}

	// a source that does not exist fails the list at its place
	auto missing = local.JoinPath(directory, "missing");
	vector<FileCopy> failing {
	    {copies[1].source, missing + "_1"}, {missing, missing + "_2"}, {copies[2].source, missing + "_3"}};
	REQUIRE_THROWS_MATCHES(local.CopyFiles(failing), std::exception,
	                       ExceptionMatches(ExceptionType::IO, Catch::Contains("Cannot open file")));
	REQUIRE(ReadCopyTestFile(local, missing + "_1") == CopyTestContents(1000, 1));
	REQUIRE(!local.FileExists(missing + "_2"));
	REQUIRE(!local.FileExists(missing + "_3"));
	local.RemoveDirectory(directory);
}

TEST_CASE("A copy inside one file system is its own, a copy across two is a read and a write", "[file_system]") {
	auto directory = CopyTestDirectory("copy_file_routing");
	auto &local = TestLocalFileSystem();
	const string marker = "counting_copy_fs";
	auto inside = local.JoinPath(directory, marker);
	local.CreateDirectory(inside);

	VirtualFileSystem vfs;
	auto counting_fs_owned = make_uniq<CountingCopyFileSystem>(marker);
	auto &counting_fs = *counting_fs_owned;
	vfs.RegisterSubSystem(std::move(counting_fs_owned));
	CopyTestFileSystem fs(vfs, TestServicesContext());

	auto contents = CopyTestContents((1ULL << 20) + 3, 8);
	auto inside_source = local.JoinPath(inside, "source");
	auto outside_source = local.JoinPath(directory, "source");
	WriteCopyTestFile(local, inside_source, contents);
	WriteCopyTestFile(local, outside_source, contents);

	// both paths belong to the sub-system
	fs.CopyFile(inside_source, local.JoinPath(inside, "target"));
	REQUIRE(counting_fs.single_copies == 1);
	REQUIRE(ReadCopyTestFile(local, local.JoinPath(inside, "target")) == contents);

	// one path belongs to it: neither file system is asked for a copy of its own
	fs.CopyFile(inside_source, local.JoinPath(directory, "from_inside"));
	fs.CopyFile(outside_source, local.JoinPath(inside, "from_outside"));
	REQUIRE(counting_fs.single_copies == 1);
	REQUIRE(ReadCopyTestFile(local, local.JoinPath(directory, "from_inside")) == contents);
	REQUIRE(ReadCopyTestFile(local, local.JoinPath(inside, "from_outside")) == contents);

	// a list is handed to each file system once, with its copies
	vector<FileCopy> copies {{inside_source, local.JoinPath(inside, "bulk_1")},
	                         {outside_source, local.JoinPath(directory, "bulk_2")},
	                         {inside_source, local.JoinPath(directory, "bulk_3")},
	                         {inside_source, local.JoinPath(inside, "bulk_4")},
	                         {outside_source, local.JoinPath(inside, "bulk_5")}};
	fs.CopyFiles(copies);
	REQUIRE(counting_fs.single_copies == 1);
	REQUIRE(counting_fs.bulk_sizes.size() == 1);
	REQUIRE(counting_fs.bulk_sizes[0] == 2);
	for (auto &copy : copies) {
		REQUIRE(ReadCopyTestFile(local, copy.target) == contents);
	}
	local.RemoveDirectory(directory);
}

TEST_CASE("CopyFile checks the access to both paths and keeps extension files reserved", "[file_system]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &fs = FileSystem::GetFileSystem(*con.context);
	auto &local = TestLocalFileSystem();
	auto directory = CopyTestDirectory("copy_file_access");
	auto allowed = local.JoinPath(directory, "allowed");
	auto denied = local.JoinPath(directory, "denied");
	local.CreateDirectory(allowed);
	local.CreateDirectory(denied);
	auto contents = CopyTestContents(1000, 9);
	auto allowed_source = local.JoinPath(allowed, "source");
	auto denied_source = local.JoinPath(denied, "source");
	WriteCopyTestFile(local, allowed_source, contents);
	WriteCopyTestFile(local, denied_source, contents);

	// a file that is no extension does not become one by a copy, an extension file may be copied to another one
	auto extension_file = local.JoinPath(allowed, "copied.duckdb_extension");
	auto reserved = ExceptionMatches(ExceptionType::PERMISSION, Catch::Contains("cannot be copied to"));
	auto no_access = ExceptionMatches(ExceptionType::PERMISSION, Catch::Contains("Cannot access file"));
	REQUIRE_THROWS_MATCHES(fs.CopyFile(allowed_source, extension_file), std::exception, reserved);
	vector<FileCopy> to_extension {{allowed_source, extension_file}};
	REQUIRE_THROWS_MATCHES(fs.CopyFiles(to_extension), std::exception, reserved);
	REQUIRE(!local.FileExists(extension_file));
	WriteCopyTestFile(local, extension_file, contents, FileFlags::FILE_FLAGS_ENABLE_EXTENSION_INSTALL);
	fs.CopyFile(extension_file, local.JoinPath(allowed, "second.duckdb_extension"));
	REQUIRE(ReadCopyTestFile(local, local.JoinPath(allowed, "second.duckdb_extension")) == contents);

	REQUIRE_NO_FAIL(con.Query(StringUtil::Format("SET allowed_directories = ['%s']", allowed)));
	REQUIRE_NO_FAIL(con.Query("SET enable_external_access = false"));
	fs.CopyFile(allowed_source, local.JoinPath(allowed, "target"));
	REQUIRE(ReadCopyTestFile(local, local.JoinPath(allowed, "target")) == contents);
	REQUIRE_THROWS_MATCHES(fs.CopyFile(denied_source, local.JoinPath(allowed, "from_denied")), std::exception,
	                       no_access);
	REQUIRE_THROWS_MATCHES(fs.CopyFile(allowed_source, local.JoinPath(denied, "to_denied")), std::exception, no_access);
	REQUIRE(!local.FileExists(local.JoinPath(allowed, "from_denied")));
	REQUIRE(!local.FileExists(local.JoinPath(denied, "to_denied")));

	// every path of a list is checked before the first file is copied
	vector<FileCopy> copies {{allowed_source, local.JoinPath(allowed, "bulk_1")},
	                         {allowed_source, local.JoinPath(denied, "bulk_2")}};
	REQUIRE_THROWS_MATCHES(fs.CopyFiles(copies), std::exception, no_access);
	REQUIRE(!local.FileExists(copies[0].target));
	REQUIRE(!local.FileExists(copies[1].target));
	local.RemoveDirectory(directory);
}

TEST_CASE("CachingFileSystemWrapper hands a copy to the file system it wraps", "[file_system]") {
	DuckDB db(nullptr);
	auto &local = TestLocalFileSystem();
	auto directory = CopyTestDirectory("copy_file_caching_wrapper");
	auto source = local.JoinPath(directory, "source");
	auto contents = CopyTestContents(1000, 10);
	WriteCopyTestFile(local, source, contents);

	CountingCopyFileSystem counting_fs("");
	BoundFileSystem bound_fs(counting_fs, TestServicesContext());
	CachingFileSystemWrapper wrapper(bound_fs, *db.instance, CachingMode::ALWAYS_CACHE);
	wrapper.CopyFile(TestServicesContext(), source, source + "_1");
	vector<FileCopy> copies {{source, source + "_2"}, {source, source + "_3"}};
	wrapper.CopyFiles(TestServicesContext(), copies);
	REQUIRE(counting_fs.single_copies == 1);
	REQUIRE(counting_fs.bulk_sizes.size() == 1);
	REQUIRE(counting_fs.bulk_sizes[0] == 2);
	for (auto suffix : {"_1", "_2", "_3"}) {
		REQUIRE(ReadCopyTestFile(local, source + suffix) == contents);
	}
	local.RemoveDirectory(directory);
}
