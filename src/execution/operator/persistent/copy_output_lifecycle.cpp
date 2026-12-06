#include "duckdb/execution/operator/persistent/copy_output_lifecycle.hpp"

#include "duckdb/common/file_system.hpp"
#include "duckdb/common/filename_pattern.hpp"
#include "duckdb/common/time_point.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/context.hpp"

#include <algorithm>

namespace duckdb {

namespace {

//! Gives the requests of a cleanup a retry deadline and takes it back when the cleanup is over
class CleanupRetryDeadline {
public:
	explicit CleanupRetryDeadline(Context &context_p) : context(context_p), previous(context_p.GetRetryDeadline()) {
		context.SetRetryDeadline(NumericCast<idx_t>(TimePoint::GetTickMs()) + CopyOutputLifecycle::CLEANUP_RETRY_MS);
	}
	~CleanupRetryDeadline() {
		context.SetRetryDeadline(previous);
	}

	bool Passed() const {
		auto deadline = context.GetRetryDeadline();
		return deadline.IsValid() && NumericCast<idx_t>(TimePoint::GetTickMs()) >= deadline.GetIndex();
	}

private:
	Context &context;
	const optional_idx previous;
};

} // namespace

CopyOutputLifecycle::CopyOutputLifecycle(ClientContext &context_p) : context(context_p) {
}

CopyOutputLifecycle::~CopyOutputLifecycle() {
	try {
		Cleanup();
	} catch (...) { // NOLINT
	}
}

CopyOutputOwnership CopyOutputLifecycle::GetOwnership(const string &path, FileNameOrigin origin) const {
	auto &fs = FileSystem::GetFileSystem(context);
	if (fs.IsRemoteFile(path)) {
		// checking a remote path costs a request for every output file. A drawn name is taken to be new without a
		// check, which rests on the UUID being unique: the file is not created exclusively. Under a stated name a
		// remote output is kept like an existing one.
		return origin == FileNameOrigin::DRAWN ? CopyOutputOwnership::REMOVE_ON_FAILURE : CopyOutputOwnership::PRESERVE;
	}
	if (fs.FileExists(path) || fs.DirectoryExists(path) || fs.IsPipe(path)) {
		return CopyOutputOwnership::PRESERVE;
	}
	return CopyOutputOwnership::REMOVE_ON_FAILURE;
}

void CopyOutputLifecycle::Cleanup() {
	vector<string> files_to_remove;
	vector<string> directories_to_remove;
	{
		annotated_lock_guard<annotated_mutex> guard(lock);
		if (successful) {
			return;
		}
		for (auto &file : files) {
			if (file.ownership == CopyOutputOwnership::REMOVE_ON_FAILURE) {
				files_to_remove.push_back(std::move(file.path));
			}
		}
		directories_to_remove = std::move(created_directories);
	}

	auto &fs = FileSystem::GetFileSystem(context);
	if (!files_to_remove.empty()) {
		// the error of the query waits for the removal, so a store that keeps failing gets a bounded time
		CleanupRetryDeadline retry_deadline(context.GetContext());
		try {
			fs.RemoveFiles(files_to_remove);
		} catch (...) { // NOLINT
			for (auto &file : files_to_remove) {
				if (retry_deadline.Passed()) {
					break;
				}
				try {
					fs.TryRemoveFile(file);
				} catch (...) { // NOLINT
				}
			}
		}
	}

	std::sort(directories_to_remove.begin(), directories_to_remove.end(), [](const string &left, const string &right) {
		if (left.size() != right.size()) {
			return left.size() > right.size();
		}
		return left < right;
	});
	directories_to_remove.erase(std::unique(directories_to_remove.begin(), directories_to_remove.end()),
	                            directories_to_remove.end());
	for (auto &directory : directories_to_remove) {
		try {
			fs.RemoveDirectoryExtended(directory, {RemoveDirectoryMode::SINGLE});
		} catch (...) { // NOLINT
		}
	}
}

void CopyOutputLifecycle::RegisterFile(string path, FileNameOrigin origin) {
	auto ownership = GetOwnership(path, origin);
	annotated_lock_guard<annotated_mutex> guard(lock);
	files.push_back({std::move(path), ownership});
}

void CopyOutputLifecycle::RegisterCreatedDirectory(string path) {
	annotated_lock_guard<annotated_mutex> guard(lock);
	created_directories.push_back(std::move(path));
}

void CopyOutputLifecycle::MarkSuccessful() noexcept {
	annotated_lock_guard<annotated_mutex> guard(lock);
	successful = true;
}

} // namespace duckdb
