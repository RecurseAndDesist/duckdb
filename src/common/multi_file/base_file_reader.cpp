#include "duckdb/common/multi_file/base_file_reader.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"
#include "duckdb/parallel/async_result.hpp"

namespace duckdb {

ColumnNameIndex::ColumnNameIndex(const ColumnNameIndex &other) {
	lock_guard<mutex> guard(other.lock);
	positions = other.positions;
	indexed_count = other.indexed_count.load();
}

ColumnNameIndex &ColumnNameIndex::operator=(const ColumnNameIndex &other) {
	if (this != &other) {
		ColumnNameIndex copy(other);
		lock_guard<mutex> guard(lock);
		positions = std::move(copy.positions);
		indexed_count = copy.indexed_count.load();
	}
	return *this;
}

ColumnNameIndex::ColumnNameIndex(ColumnNameIndex &&other) noexcept
    : indexed_count(other.indexed_count.load()), positions(std::move(other.positions)) {
	other.positions.clear();
	other.indexed_count = DConstants::INVALID_INDEX;
}

ColumnNameIndex &ColumnNameIndex::operator=(ColumnNameIndex &&other) noexcept {
	if (this != &other) {
		positions = std::move(other.positions);
		indexed_count = other.indexed_count.load();
		other.positions.clear();
		other.indexed_count = DConstants::INVALID_INDEX;
	}
	return *this;
}

static const Identifier &IndexedName(const MultiFileColumnDefinition &column) {
	return column.name;
}

static const Identifier &IndexedName(const Identifier &name) {
	return name;
}

static Identifier IndexedName(const string &name) {
	return Identifier(name);
}

template <class T>
void ColumnNameIndex::BuildInternal(const vector<T> &names) {
	positions.clear();
	for (idx_t i = 0; i < names.size(); i++) {
		positions.emplace(IndexedName(names[i]), i);
	}
	indexed_count = names.size();
}

template <class T>
optional_idx ColumnNameIndex::FindInternal(const vector<T> &names, const Identifier &name) {
	if (indexed_count != names.size()) {
		lock_guard<mutex> guard(lock);
		if (indexed_count != names.size()) {
			BuildInternal(names);
		}
	}
	// the index is read without the lock - it only changes again when the names do
	auto entry = positions.find(name);
	if (entry == positions.end()) {
		return optional_idx();
	}
	// names that changed without a change of their number would be found at their old position
	D_ASSERT(entry->second < names.size() && IndexedName(names[entry->second]) == name);
	return entry->second;
}

void ColumnNameIndex::Build(const vector<MultiFileColumnDefinition> &columns) {
	lock_guard<mutex> guard(lock);
	BuildInternal(columns);
}

void ColumnNameIndex::Build(const vector<Identifier> &names) {
	lock_guard<mutex> guard(lock);
	BuildInternal(names);
}

void ColumnNameIndex::Build(const vector<string> &names) {
	lock_guard<mutex> guard(lock);
	BuildInternal(names);
}

optional_idx ColumnNameIndex::Find(const Identifier &name) const {
	if (indexed_count == DConstants::INVALID_INDEX) {
		// nothing is indexed - "positions" is not read, since another thread can be filling it for the first time
		return optional_idx();
	}
	auto entry = positions.find(name);
	if (entry == positions.end()) {
		return optional_idx();
	}
	return entry->second;
}

optional_idx ColumnNameIndex::FindOrBuild(const vector<MultiFileColumnDefinition> &columns, const Identifier &name) {
	return FindInternal(columns, name);
}

optional_idx ColumnNameIndex::FindOrBuild(const vector<Identifier> &names, const Identifier &name) {
	return FindInternal(names, name);
}

optional_idx ColumnNameIndex::FindOrBuild(const vector<string> &names, const Identifier &name) {
	return FindInternal(names, name);
}

unique_ptr<BaseStatistics> BaseFileReader::GetStatistics(ClientContext &context, const Identifier &name) {
	return nullptr;
}

optional_idx BaseFileReader::FindColumn(const Identifier &name) const {
	return column_name_index.FindOrBuild(columns, name);
}

unique_ptr<BaseStatistics> BaseFileReader::GetVirtualColumnStatistics(ClientContext &context,
                                                                      column_t virtual_column_id) {
	return nullptr;
}

shared_ptr<BaseUnionData> BaseFileReader::GetUnionData(idx_t file_idx) {
	throw NotImplementedException("Union by name not supported for reader of type %s", GetReaderType());
}

void BaseFileReader::PrepareScan(ClientContext &, GlobalTableFunctionState &, LocalTableFunctionState &) {
}

AsyncResult BaseFileReader::ScheduleIO(ClientContext &, GlobalTableFunctionState &, LocalTableFunctionState &) {
	return SourceResultType::HAVE_MORE_OUTPUT;
}

void BaseFileReader::PrepareReader(ClientContext &context, GlobalTableFunctionState &) {
}

void BaseFileReader::PrepareReadAhead(ClientContext &context, GlobalTableFunctionState &) {
}

void BaseFileReader::FinishFile(ClientContext &context, GlobalTableFunctionState &gstate) {
}

double BaseFileReader::GetProgressInFile(ClientContext &context) {
	return 0;
}

InsertionOrderPreservingMap<Value> BaseFileReader::GetMetadata() const {
	return {};
}

unique_ptr<BaseStatistics> BaseUnionData::GetStatistics(ClientContext &context, const Identifier &name) {
	return nullptr;
}

optional_idx BaseUnionData::FindColumn(const Identifier &name) const {
	return column_name_index.FindOrBuild(names, name);
}

} // namespace duckdb
