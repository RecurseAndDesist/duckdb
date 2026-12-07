#include "catch.hpp"
#include "duckdb/common/hive_partitioning.hpp"
#include "duckdb/common/vector.hpp"

using namespace duckdb;

// The name of a remote file reaches the partition scan only through its file system, which the tests do not have, so
// the comparison of scheme and authority with those of the root cannot be reached from SQL
TEST_CASE("Hive partitions below a root of a remote file system", "[hive]") {
	const string file = "s3://bucket/year=2024/sales/part=1/data.parquet";
	const std::map<string, string> table_partitions {{"part", "1"}};

	REQUIRE(HivePartitioning::Parse(file).size() == 2);
	REQUIRE(HivePartitioning::Parse(file, vector<string> {"s3://bucket/year=2024/sales"}) == table_partitions);
	REQUIRE(HivePartitioning::Parse(file, vector<string> {"S3://bucket/./year=2024//sales/"}) == table_partitions);
	REQUIRE(HivePartitioning::Parse(file, vector<string> {"s3://bucket"}).size() == 2);
	// a query string stays with the file name
	REQUIRE(HivePartitioning::Parse("https://host:8080/year=2024/sales/part=1/data.parquet?version=3&k=v",
	                                vector<string> {"https://host:8080/year=2024/sales"}) == table_partitions);
	// a file directly in the root has no partitions
	REQUIRE(HivePartitioning::Parse("s3://bucket/a/b", vector<string> {"s3://bucket/a"}).empty());

	// another bucket, another scheme, no scheme, the bucket as a directory
	for (auto &root :
	     {"s3://other/year=2024/sales", "gcs://bucket/year=2024/sales", "/year=2024/sales", "bucket/year=2024/sales"}) {
		REQUIRE_THROWS_WITH(HivePartitioning::Parse(file, vector<string> {root}),
		                    Catch::Contains("is not below the hive_partitioning_root"));
	}
}
