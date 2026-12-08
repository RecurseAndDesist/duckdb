#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/common/multi_file/table_function_multi_file.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"

#include <thread>

using namespace duckdb;

namespace {
constexpr idx_t WIDE_COLUMN_COUNT = 4000;

//! Binds the columns a, B, c and a second b - for the file "renamed" four columns of other names, and for the file
//! "wide" the columns w0, w1, ...
unique_ptr<FunctionData> LookupTestBind(ClientContext &, TableFunctionBindInput &input,
                                        vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto file = input.inputs[0].GetValue<string>();
	vector<string> bound {"a", "B", "c", "b"};
	if (file == "renamed") {
		bound = {"c", "x", "y", "a"};
	} else if (file == "wide") {
		bound.clear();
		for (idx_t i = 0; i < WIDE_COLUMN_COUNT; i++) {
			bound.push_back("w" + to_string(i));
		}
	}
	for (auto &name : bound) {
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

shared_ptr<TableFunctionFileReader> BindLookupTestReader(ClientContext &context, const string &file) {
	TableFunction function("lookup_test", {LogicalType::VARCHAR}, LookupTestScan, LookupTestBind);
	function.statistics = LookupTestStatistics;
	auto reader = make_shared_ptr<TableFunctionFileReader>(function, OpenFileInfo(file), named_argument_map_t(),
	                                                       TableFunctionMultiFileSettings());
	reader->BindFunction(context, TableFunctionFileReaderOptions(), MultiFileOptions(), true);
	return reader;
}
} // namespace

// This is a C++ test because SQL reaches none of it. No registered function calls FindColumn on a reader, binds two
// columns of the same name, binds one reader twice or changes the columns of a reader that was asked. No statement
// has two threads ask one reader. And no statement can see whether a reader holds an index that nobody asked for
TEST_CASE("A file reader indexes its names when a column is first looked up by name", "[multifile]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto &context = *con.context;
	auto reader = BindLookupTestReader(context, "lookup-test");
	auto union_data = reader->GetUnionData(1);

	// binding a file builds no index, also not when the file is bound for the schema of a scan
	REQUIRE(!reader->name_index.Find(Identifier("a")).IsValid());
	REQUIRE(!reader->column_name_index.Find(Identifier("a")).IsValid());
	REQUIRE(!union_data->column_name_index.Find(Identifier("a")).IsValid());

	// of two columns with the same name the first is found
	vector<pair<string, int64_t>> expected {{"a", 0}, {"b", 1}, {"c", 2}};
	for (auto &entry : expected) {
		Identifier name(entry.first);
		REQUIRE(Position(reader->GetStatistics(context, name)) == entry.second);
		REQUIRE(Position(union_data->GetStatistics(context, name)) == entry.second);
		REQUIRE(Position(reader->FindColumn(name)) == entry.second);
		REQUIRE(Position(union_data->FindColumn(name)) == entry.second);
	}

	// the lookups were answered by an index
	REQUIRE(Position(reader->name_index.Find(Identifier("c"))) == 2);
	REQUIRE(Position(reader->column_name_index.Find(Identifier("c"))) == 2);
	REQUIRE(Position(union_data->column_name_index.Find(Identifier("c"))) == 2);

	// a reader that is bound again answers for the names of that bind, which are as many as those of the first
	reader->file = OpenFileInfo("renamed");
	reader->BindFunction(context, TableFunctionFileReaderOptions(), MultiFileOptions(), true);
	REQUIRE(Position(reader->GetStatistics(context, Identifier("a"))) == 3);
	REQUIRE(Position(reader->FindColumn(Identifier("a"))) == 3);
	REQUIRE(Position(reader->GetStatistics(context, Identifier("b"))) == -1);
	REQUIRE(Position(reader->FindColumn(Identifier("b"))) == -1);

	// a column that is added to a reader that was asked is found, as the virtual columns of a scan are
	reader->columns.emplace_back("d", LogicalType::BIGINT);
	REQUIRE(Position(reader->FindColumn(Identifier("d"))) == 4);
}

TEST_CASE("Several threads look up the columns of one file reader by name", "[multifile]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto &context = *con.context;
	// the threads start together and each asks first, so that more than one of them finds the names not indexed
	for (idx_t round = 0; round < 10; round++) {
		auto reader = BindLookupTestReader(context, "wide");
		auto union_data = reader->GetUnionData(1);
		atomic<bool> start {false};
		atomic<idx_t> correct {0};
		vector<std::thread> threads;
		for (idx_t t = 0; t < 8; t++) {
			threads.emplace_back([&, t]() {
				while (!start) {
				}
				auto position = NumericCast<int64_t>(WIDE_COLUMN_COUNT - 1 - t);
				Identifier name("w" + to_string(position));
				if (Position(reader->GetStatistics(context, name)) == position &&
				    Position(reader->FindColumn(name)) == position &&
				    Position(union_data->GetStatistics(context, name)) == position) {
					correct++;
				}
			});
		}
		start = true;
		for (auto &thread : threads) {
			thread.join();
		}
		REQUIRE(correct == 8);
	}
}
