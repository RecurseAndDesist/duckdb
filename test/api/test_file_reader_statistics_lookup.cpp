#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/common/multi_file/table_function_multi_file.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"

#include <thread>
#include <type_traits>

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

shared_ptr<TableFunctionFileReader> BindReader(ClientContext &context, const TableFunction &function,
                                               const string &file) {
	auto reader = make_shared_ptr<TableFunctionFileReader>(function, OpenFileInfo(file), named_argument_map_t(),
	                                                       TableFunctionMultiFileSettings());
	reader->BindFunction(context, TableFunctionFileReaderOptions(), MultiFileOptions(), true);
	return reader;
}

shared_ptr<TableFunctionFileReader> BindLookupTestReader(ClientContext &context, const string &file,
                                                         bool has_statistics = true) {
	TableFunction function("lookup_test", {LogicalType::VARCHAR}, LookupTestScan, LookupTestBind);
	if (has_statistics) {
		function.statistics = LookupTestStatistics;
	}
	return BindReader(context, function, file);
}
} // namespace

// a move of an index does not copy it
static_assert(std::is_nothrow_move_constructible<ColumnNameIndex>::value, "ColumnNameIndex is not moved");
static_assert(std::is_nothrow_move_assignable<ColumnNameIndex>::value, "ColumnNameIndex is not moved");

// This is a C++ test because SQL reaches none of it. No registered function calls FindColumn on a reader, binds two
// columns of the same name, binds one reader twice, changes the columns of a reader that was asked or copies an index.
// No statement has two threads ask one reader, or asks for the statistics of a position that it did not bind. And no
// statement can see whether a reader holds an index that nobody asked for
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

	// a copy holds the names of the index it was made from, and leaves them there
	ColumnNameIndex copy(reader->column_name_index);
	REQUIRE(Position(copy.Find(Identifier("c"))) == 2);
	ColumnNameIndex assigned;
	assigned = copy;
	REQUIRE(Position(assigned.Find(Identifier("c"))) == 2);
	REQUIRE(Position(copy.Find(Identifier("c"))) == 2);
	REQUIRE(Position(reader->column_name_index.Find(Identifier("c"))) == 2);
	// a move takes them: the index that was moved from holds no names afterwards
	ColumnNameIndex moved(std::move(copy));
	REQUIRE(Position(moved.Find(Identifier("c"))) == 2);
	REQUIRE(Position(copy.Find(Identifier("c"))) == -1);
	assigned = ColumnNameIndex();
	REQUIRE(Position(assigned.Find(Identifier("c"))) == -1);
	assigned = std::move(moved);
	REQUIRE(Position(assigned.Find(Identifier("c"))) == 2);
	REQUIRE(Position(moved.Find(Identifier("c"))) == -1);
	// an index that was moved from indexes the names it is asked for next, also when they are as many as it held
	vector<string> other_names {"x", "c", "y", "z"};
	REQUIRE(Position(moved.FindOrBuild(other_names, Identifier("c"))) == 1);
	// names that change without a change of their number are indexed by Build
	other_names[1] = "d";
	moved.Build(other_names);
	REQUIRE(Position(moved.Find(Identifier("d"))) == 1);

	// a reader that is bound again answers for the names of that bind, which are as many as those of the first
	reader->file = OpenFileInfo("renamed");
	reader->BindFunction(context, TableFunctionFileReaderOptions(), MultiFileOptions(), true);
	REQUIRE(Position(reader->GetStatistics(context, Identifier("a"))) == 3);
	REQUIRE(Position(reader->FindColumn(Identifier("a"))) == 3);
	REQUIRE(Position(reader->GetStatistics(context, Identifier("b"))) == -1);
	REQUIRE(Position(reader->FindColumn(Identifier("b"))) == -1);

	// a column that is added to a reader that was asked is found, as the virtual columns of a scan are. The index
	// itself only holds it once the reader was asked again
	reader->columns.emplace_back("d", LogicalType::BIGINT);
	REQUIRE(Position(reader->column_name_index.Find(Identifier("d"))) == -1);
	REQUIRE(Position(reader->FindColumn(Identifier("d"))) == 4);
	REQUIRE(Position(reader->column_name_index.Find(Identifier("d"))) == 4);

	// a function without statistics is not asked for a name, so its reader does not index the names it bound
	auto no_statistics = BindLookupTestReader(context, "lookup-test", false);
	REQUIRE(Position(no_statistics->GetStatistics(context, Identifier("a"))) == -1);
	REQUIRE(Position(no_statistics->name_index.Find(Identifier("a"))) == -1);
	REQUIRE(Position(no_statistics->FindColumn(Identifier("a"))) == 0);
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

TEST_CASE("A thread probes the index of a file reader that another thread asks for the first time", "[multifile]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto &context = *con.context;
	auto position = NumericCast<int64_t>(WIDE_COLUMN_COUNT - 1);
	Identifier name("w" + to_string(position));
	for (idx_t round = 0; round < 10; round++) {
		auto reader = BindLookupTestReader(context, "wide");
		atomic<bool> start {false};
		atomic<bool> asked {false};
		atomic<idx_t> wrong {0};
		// the probes find nothing until the names are indexed, and the position of the column from then on
		std::thread probe([&]() {
			while (!start) {
			}
			bool done = false;
			while (!done) {
				done = asked;
				auto in_columns = Position(reader->column_name_index.Find(name));
				auto in_names = Position(reader->name_index.Find(name));
				if ((in_columns != -1 && in_columns != position) || (in_names != -1 && in_names != position)) {
					wrong++;
				}
			}
		});
		std::thread ask([&]() {
			while (!start) {
			}
			if (Position(reader->FindColumn(name)) != position ||
			    Position(reader->GetStatistics(context, name)) != position) {
				wrong++;
			}
			asked = true;
		});
		start = true;
		ask.join();
		probe.join();
		REQUIRE(wrong == 0);
		REQUIRE(Position(reader->column_name_index.Find(name)) == position);
		REQUIRE(Position(reader->name_index.Find(name)) == position);
	}
}

TEST_CASE("The statistics of a Parquet file are read by position within its columns only", "[multifile]") {
	DuckDB db(nullptr);
	if (!db.ExtensionIsLoaded("parquet")) {
		return;
	}
	Connection con(db);
	auto path = TestCreatePath("statistics_lookup_position.parquet");
	REQUIRE_NO_FAIL(
	    con.Query("COPY (SELECT range AS a, range + 10 AS b FROM range(5)) TO '" + path + "' (FORMAT parquet)"));
	con.BeginTransaction();
	auto &context = *con.context;
	auto &entry = Catalog::GetEntry<TableFunctionCatalogEntry>(
	    context, QualifiedName("system", "main", "read_single_parquet_file"));
	auto function = *entry.functions.GetFunctionByArguments(context, {LogicalType::VARCHAR});
	auto reader = BindReader(context, function, path);
	REQUIRE(reader->names.size() == 2);
	REQUIRE(function.statistics);

	// the minimum of a is 0 and that of b is 10
	REQUIRE(Position(function.statistics(context, reader->bind_data.get(), 0)) == 0);
	REQUIRE(Position(function.statistics(context, reader->bind_data.get(), 1)) == 10);
	// a statement asks for the columns it bound and for virtual columns - any other position has no statistics
	REQUIRE(!function.statistics(context, reader->bind_data.get(), 2));
	REQUIRE(!function.statistics(context, reader->bind_data.get(), 1000));
}
