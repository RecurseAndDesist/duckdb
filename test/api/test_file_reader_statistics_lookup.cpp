#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/common/multi_file/table_function_multi_file.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"

using namespace duckdb;

namespace {
//! Binds the columns a, B, c and a second b
unique_ptr<FunctionData> LookupTestBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &return_types,
                                        vector<Identifier> &names) {
	for (auto &name : {"a", "B", "c", "b"}) {
		names.emplace_back(name);
		return_types.push_back(LogicalType::BIGINT);
	}
	return make_uniq<TableFunctionData>();
}

//! The statistics of a column hold its position
unique_ptr<BaseStatistics> LookupTestStatistics(ClientContext &, const FunctionData *, column_t column_index) {
	auto stats = NumericStats::CreateEmpty(LogicalType::BIGINT);
	NumericStats::SetMin(stats, Value::BIGINT(NumericCast<int64_t>(column_index)));
	NumericStats::SetMax(stats, Value::BIGINT(NumericCast<int64_t>(column_index)));
	return stats.ToUnique();
}

void LookupTestScan(ClientContext &, TableFunctionInput &, DataChunk &) {
	throw InternalException("Lookup test does not scan");
}

//! The position the statistics were read for, -1 without statistics
int64_t Position(unique_ptr<BaseStatistics> stats) {
	return stats ? NumericStats::Min(*stats).GetValue<int64_t>() : -1;
}

int64_t Position(optional_idx position) {
	return position.IsValid() ? NumericCast<int64_t>(position.GetIndex()) : -1;
}
} // namespace

// SQL does not reach this: a scan only asks the readers it bound with schema_only for statistics. A reader that is
// bound without it, as a caller of this interface outside of the multi-file scan can, has no index of its names
TEST_CASE("A wrapped file reader finds the statistics of a column by name with and without an index", "[multifile]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto &context = *con.context;
	TableFunction function("lookup_test", {LogicalType::VARCHAR}, LookupTestScan, LookupTestBind);
	function.statistics = LookupTestStatistics;
	TableFunctionFileReaderOptions options;
	MultiFileOptions file_options;
	auto reader = make_shared_ptr<TableFunctionFileReader>(function, OpenFileInfo("lookup-test"),
	                                                       named_argument_map_t(), TableFunctionMultiFileSettings());

	auto schema_only = GENERATE(true, false);
	reader->BindFunction(context, options, file_options, schema_only);
	REQUIRE((reader->name_index != nullptr) == schema_only);
	auto union_data = reader->GetUnionData(1);
	REQUIRE((union_data->Cast<TableFunctionUnionData>().name_index != nullptr) == schema_only);

	// names compare case-insensitively and of two columns with the same name the first is found
	vector<pair<string, int64_t>> expected {{"a", 0}, {"A", 0}, {"B", 1}, {"b", 1}, {"c", 2}, {"d", -1}, {"", -1}};
	for (auto &entry : expected) {
		Identifier name(entry.first);
		REQUIRE(Position(reader->GetStatistics(context, name)) == entry.second);
		REQUIRE(Position(union_data->GetStatistics(context, name)) == entry.second);
		REQUIRE(Position(reader->FindColumn(name)) == entry.second);
		REQUIRE(Position(union_data->FindColumn(name)) == entry.second);
	}

	// union data that is filled in by hand has no index either
	TableFunctionUnionData manual(OpenFileInfo("lookup-test"));
	manual.names = {"x", "y"};
	manual.bind_data = reader->bind_data;
	manual.statistics = LookupTestStatistics;
	REQUIRE(Position(manual.GetStatistics(context, Identifier("Y"))) == 1);
	REQUIRE(Position(manual.GetStatistics(context, Identifier("a"))) == -1);
}

TEST_CASE("A wrapped function without statistics gets no index", "[multifile]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto &context = *con.context;
	TableFunction function("lookup_test", {LogicalType::VARCHAR}, LookupTestScan, LookupTestBind);
	TableFunctionFileReaderOptions options;
	MultiFileOptions file_options;
	auto reader = make_shared_ptr<TableFunctionFileReader>(function, OpenFileInfo("lookup-test"),
	                                                       named_argument_map_t(), TableFunctionMultiFileSettings());
	reader->BindFunction(context, options, file_options, true);
	REQUIRE(!reader->name_index);
	REQUIRE(!reader->GetStatistics(context, Identifier("a")));
	REQUIRE(!reader->GetUnionData(1)->GetStatistics(context, Identifier("a")));
	REQUIRE(Position(reader->FindColumn(Identifier("C"))) == 2);
}
