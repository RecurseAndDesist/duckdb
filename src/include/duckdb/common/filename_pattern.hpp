//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/common/filename_pattern.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/file_system.hpp"
#include "duckdb/common/types/uuid.hpp"

namespace duckdb {

class Serializer;
class Deserializer;

enum class FileNameSegmentType : uint8_t { LITERAL, UUID_V4, UUID_V7, OFFSET };

struct FileNameSegment {
	FileNameSegment() = default;
	explicit FileNameSegment(string data);
	explicit FileNameSegment(FileNameSegmentType type);

	FileNameSegmentType type;
	string data;

public:
	void Serialize(Serializer &serializer) const;
	static FileNameSegment Deserialize(Deserializer &deserializer);
};

//! Whether the name of an output file is known to be new
enum class FileNameOrigin {
	//! The last component of the path is not proven to hold a UUID that was drawn for this file, so a file of that
	//! name can exist before the statement runs. A UUID in a directory of the path does not count.
	STATED,
	//! The last component of the path holds a UUID that was drawn for this file
	DRAWN
};

//! A path created from a FilenamePattern, together with the origin of its name
struct CreatedFilename {
	string path;
	FileNameOrigin origin = FileNameOrigin::STATED;
};

class FilenamePattern {
public:
	FilenamePattern();
	FilenamePattern(string base, idx_t pos, bool uuid, vector<FileNameSegment> segments);

public:
	void SetFilenamePattern(const string &pattern);
	string CreateFilename(FileSystem &fs, const string &path, const string &extension, idx_t offset) const;
	//! Creates the path of a file in the directory "path", together with the origin of its name. The origin is decided
	//! on the created path, not on the pattern: joining the name onto the directory normalizes it, so a ".." in the
	//! pattern or in the extension can drop the UUID again.
	CreatedFilename CreateFilenameWithOrigin(FileSystem &fs, const string &path, const string &extension,
	                                         idx_t offset) const;

	void Serialize(Serializer &serializer) const;
	static FilenamePattern Deserialize(Deserializer &deserializer);

	bool HasUUID() const;

	const vector<FileNameSegment> &Segments() const {
		return segments;
	}

public:
	// serialization code for backwards compatibility
	string SerializeBase() const;
	idx_t SerializePos() const;
	vector<FileNameSegment> SerializeSegments() const;

private:
	vector<FileNameSegment> segments;
};

} // namespace duckdb
