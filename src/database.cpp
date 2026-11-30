#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"
#include "duckdb/common/vector_operations/generic_executor.hpp"
#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/parser/parsed_data/create_type_info.hpp"
#include "rapi.hpp"

// Avoid clash with TRUE and FALSE macros in older rtools
#undef TRUE
#undef FALSE

using namespace duckdb;

static bool CastRstringToVarchar(Vector &source, Vector &result, idx_t count, CastParameters &parameters) {
	GenericExecutor::ExecuteUnary<PrimitiveType<uintptr_t>, PrimitiveType<string_t>>(
	    source, result, count,
	    [&](PrimitiveType<uintptr_t> input) { return StringVector::AddString(result, (const char *)input.val); });
	return true;
}

[[cpp11::register]] duckdb::db_eptr_t rapi_startup(std::string dbdir, bool readonly, cpp11::list configsexp,
                                                   bool environment_scan, bool allow_extensions) {
	// Hard stop when poisoned: every DuckDB session starts here, so this single
	// guard ensures no test or example can reach the C++ engine on CRAN.
	DUCKDB_R_POISON_GUARD();

	const char *dbdirchar;

	if (dbdir.length() == 0 || dbdir.compare(IN_MEMORY_PATH) == 0) {
		dbdirchar = NULL;
	} else {
		dbdirchar = dbdir.c_str();
	}

	DBConfig config;
	if (readonly) {
		config.options.access_mode = AccessMode::READ_ONLY;
	}
	config.SetOptionByName("duckdb_api", "r-dbi");

	auto confignames = configsexp.names();

	for (auto it = confignames.begin(); it != confignames.end(); ++it) {
		std::string key = *it;
		std::string val = cpp11::as_cpp<std::string>(configsexp[key]);
		try {
			config.SetOptionByName(Identifier(key), Value(val));
		} catch (std::exception &e) {
			rapi_error_with_context("rapi_startup", ErrorData(e));
		}
	}

	// FIXME: Rewrite properly with shared pointers
	auto wrapper_ = make_uniq<DBWrapper>();
	DBWrapper *wrapper = wrapper_.get();
	wrapper->environment_scan = environment_scan;
	wrapper->allow_extensions = allow_extensions;

	try {
		auto data1 = make_uniq<ReplacementDataDBWrapper>();
		data1->wrapper = wrapper;
		config.replacement_scans.emplace_back(ArrowScanReplacement, std::move(data1));

		if (environment_scan) {
			auto data2 = make_uniq<ReplacementDataDBWrapper>();
			data2->wrapper = wrapper;
			config.replacement_scans.emplace_back(EnvironmentScanReplacement, std::move(data2));
		}
		wrapper->db = make_uniq<DuckDB>(dbdirchar, &config);

		auto &instance = *wrapper->db->instance;
		auto &catalog = Catalog::GetSystemCatalog(instance);
		auto transaction = CatalogTransaction::GetSystemTransaction(instance);
		auto &schema = catalog.GetSchema(transaction, DEFAULT_SCHEMA);
		auto scan_entry = schema.GetEntry(transaction, CatalogType::TABLE_FUNCTION_ENTRY, "arrow_scan");
		auto &arrow_scan = scan_entry->Cast<TableFunctionCatalogEntry>();
		arrow_scan.functions.ApplyToFunctions([](TableFunction &function) {
			function.global_initialization = TableFunctionInitialization::INITIALIZE_ON_SCHEDULE;
		});
	} catch (std::exception &e) {
		rapi_error_with_context("rapi_startup", ErrorData(e));
	}
	D_ASSERT(wrapper->db);

	DataFrameScanFunction scan_fun;
	CreateTableFunctionInfo info(scan_fun);
	Connection conn(*wrapper->db);
	auto &context = *conn.context;
	auto &catalog = Catalog::GetSystemCatalog(context);
	context.transaction.BeginTransaction();

	catalog.CreateTableFunction(context, &info);

	auto &runtime_config = DBConfig::GetConfig(context);

	auto &casts = runtime_config.GetCastFunctions();
	casts.RegisterCastFunction(RStringsType::Get(), LogicalType::VARCHAR, CastRstringToVarchar);

	context.transaction.Commit();

	auto dual = new DBWrapperDual(wrapper_.release());
	wrapper = nullptr;

	return db_eptr_t(dual);
}

[[cpp11::register]] bool rapi_lock(duckdb::db_eptr_t dual) {
	if (!dual || !dual.get()) {
		rapi_error_with_context("rapi_lock", "Invalid database reference");
	}
	dual->lock();
	return dual->has();
}

[[cpp11::register]] void rapi_unlock(duckdb::db_eptr_t dual) {
	if (!dual || !dual.get()) {
		rapi_error_with_context("rapi_unlock", "Invalid database reference");
	}
	dual->unlock();
}

[[cpp11::register]] bool rapi_is_locked(duckdb::db_eptr_t dual) {
	if (!dual || !dual.get()) {
		rapi_error_with_context("rapi_is_locked", "Invalid database reference");
	}
	return dual->is_locked();
}

// Whether the reference still points at a live database. A predicate: it does not
// lock, connect or query, and a released reference answers false rather than raising.
[[cpp11::register]] bool rapi_database_valid(duckdb::db_eptr_t dual) {
	if (!dual || !dual.get()) {
		return false;
	}
	auto wrapper = dual->get();
	if (!wrapper || !wrapper->db) {
		return false;
	}
	return true;
}

[[cpp11::register]] void rapi_shutdown(duckdb::db_eptr_t dbsexp) {
	// An object parked during the last R callback holds its client context, and with it the database:
	// destroy it before shutting the database down, or the file stays open (#2934).
	// A no-op inside a callback, as everywhere: a finalizer may shut down there.
	RCallbackScope::Drain();
	auto db_wrapper = dbsexp.release();
	if (db_wrapper) {
		db_wrapper->reset();
		delete db_wrapper;
	}
}
