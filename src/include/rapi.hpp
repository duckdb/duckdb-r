#pragma once

// Avoid clash with TRUE and FALSE macros in older rtools
#undef TRUE
#undef FALSE

#include "cpp11.hpp"

#include <Rdefines.h>
#include <R_ext/Altrep.h>
#include <Rversion.h>

#include "duckdb.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/arrow/arrow.hpp"
#include "duckdb/main/query_result_stream.hpp"
#include "duckdb/function/table/arrow/arrow_duck_schema.hpp"

#include "convert.hpp"

#include <atomic>

// Avoid clash with TRUE and FALSE macros in older rtools
#undef TRUE
#undef FALSE

#if defined(R_VERSION) && R_VERSION >= R_Version(4, 3, 0)
#define R_HAS_ALTLIST
#endif

#define DUCKDB_PACKAGE_NAME "duckdb"

// CRAN guard / engine poisoning
//
// DuckDB ships its own large C++ engine. Exercising it (running the test suite
// or the runnable examples) is too heavy for CRAN's check farm, and checks
// were very fragile in the past. Everything that touches the C++ code is gated
// behind the DUCKDB_R_RUN_TESTS environment variable on the R side (see
// tests/testthat.R and R/cran-guard.R). That variable is unset on CRAN and set
// in our own continuous integration.
//
// When duckdb is additionally built with -DDUCKDB_R_POISON_ENGINE, every C++
// API entry point aborts immediately. Such a build is used in CI *without*
// setting DUCKDB_R_RUN_TESTS to prove that the R-side guards are effective: if
// any test or example reaches the C++ engine, the check fails loudly.
#ifdef DUCKDB_R_POISON_ENGINE
#define DUCKDB_R_POISON_GUARD()                                                                                        \
	cpp11::stop("This duckdb build is poisoned (-DDUCKDB_R_POISON_ENGINE) to check that the DuckDB C++ engine"         \
	            "is not exercised during R CMD check.")
#else
#define DUCKDB_R_POISON_GUARD() ((void)0)
#endif

// ALTREP re-entrancy guard.
//
// R calls ALTREP methods from arbitrary points inside the interpreter, and
// evaluating R code from there is not supported: the evaluation allocates,
// can garbage-collect, runs condition handlers, and can re-enter the very
// ALTREP object whose method is on the stack. A method that reports its
// failure by calling an R function therefore turns one error into unbounded
// recursion (duckdb/duckdb-r#1796).
//
// rapi_error_with_context() normally reports errors by calling the
// duckdb::rapi_error() R function. While an AltrepGuard is on the stack it
// throws std::runtime_error instead; BEGIN_CPP11/END_CPP11 catches that,
// unwinds the C++ frames, and only then raises the error with
// Rf_errorcall() -- the interface R sanctions for C code.
//
// The guard nests. It relies on its destructor running, so every call into R
// made below an active guard must go through cpp11::safe[] (which converts a
// long-jmp into a C++ exception) rather than calling the R API directly; a raw
// long-jmp past the guard would leave the counter stuck and silently degrade
// every later error.
//
// The counter is shared across threads rather than thread_local. R's
// evaluator enters an ALTREP method on R's thread, and an engine thread enters
// one too when a task binds the data frame scan, which reads a converted
// column through its class's methods (`DataFrameScanBind`, src/scan.cpp).
// Two threads can write the counter at once, so it is updated with
// read-modify-write operations, relaxed because it orders no other memory.
// rapi_error_with_context() reads it from DuckDB's data frame scan too, which
// runs in parallel (`DataFrameScanFunc`). A thread_local counter would
// read 0 on a worker thread and send it into R from a non-R thread, which is
// worse than what the guard prevents; sharing sends it down the throwing branch
// instead. That is a mitigation, not a cure -- a worker that reaches the helper
// while no ALTREP method is active still calls into R, which is the rule in
// handbook/architecture/glue/threading/, not something this guard can hold.
class AltrepGuard {
public:
	AltrepGuard() {
		depth.fetch_add(1, std::memory_order_relaxed);
	}
	~AltrepGuard() {
		depth.fetch_sub(1, std::memory_order_relaxed);
	}
	AltrepGuard(const AltrepGuard &) = delete;
	AltrepGuard &operator=(const AltrepGuard &) = delete;
	static bool IsActive() {
		return depth.load(std::memory_order_relaxed) > 0;
	}

private:
	static std::atomic<int> depth;
};

// Helper functions to communicate errors via R's stop() function with context information
[[noreturn]] void rapi_error_with_context(const std::string &context, const std::string &message);
[[noreturn]] void rapi_error_with_context(const std::string &context, const std::exception &e);
[[noreturn]] void rapi_error_with_context(const std::string &context, const duckdb::ErrorData &error_data);

namespace duckdb {

typedef unordered_map<std::string, cpp11::list> arrow_scans_t;

class EnvironmentScanScope;

// Shared with the engine so a stream can keep scans usable after disconnect.
struct EnvironmentScanState {
	EnvironmentScanScope *active = nullptr;
};

struct DBWrapper {
	duckdb::unique_ptr<DuckDB> db;
	arrow_scans_t arrow_scans;
	mutex lock;
	std::shared_ptr<EnvironmentScanState> environment_scan;
	bool allow_extensions = true;
};

// Only installed while R calls the engine. Restoring the previous scope also permits a
// callback to bind a relation on another connection to the same database.
class EnvironmentScanScope {
public:
	EnvironmentScanScope(const std::shared_ptr<EnvironmentScanState> &state_p, SEXP env_p,
	                     const ConvertOpts &convert_opts_p)
	    : state(state_p), convert_opts(convert_opts_p), env(state ? env_p : R_NilValue) {
		if (state) {
			registered_dfs = cpp11::safe[Rf_cons](R_NilValue, R_NilValue);
			previous = state->active;
			state->active = this;
		}
	}
	~EnvironmentScanScope() {
		if (state) {
			state->active = previous;
		}
	}
	EnvironmentScanScope(const EnvironmentScanScope &) = delete;
	EnvironmentScanScope &operator=(const EnvironmentScanScope &) = delete;

	SEXP RegisteredDataFrames() const {
		return registered_dfs;
	}

	SEXP Environment() const {
		return env;
	}

	const ConvertOpts &ConversionOptions() const {
		return convert_opts;
	}

	void RegisterDataFrame(SEXP df) {
		SEXP node = Rf_cons(df, CDR(registered_dfs));
		SETCDR(registered_dfs, node);
	}

private:
	std::shared_ptr<EnvironmentScanState> state;
	const ConvertOpts convert_opts;
	cpp11::sexp env;
	cpp11::sexp registered_dfs;
	EnvironmentScanScope *previous = nullptr;
};

template <class T>
class DualWrapper {
public:
	DualWrapper(T *db) : precious_(db) {
	}
	DualWrapper(std::shared_ptr<T> db) : precious_(db) {
	}
	DualWrapper(DualWrapper *dual) : precious_(dual->get()) {
		if (!precious_) {
			rapi_error_with_context("DualWrapper", "dual is already released");
		}
	}
	~DualWrapper() {
		if (has()) {
			cpp11::warning("Database is garbage-collected, use dbConnect(duckdb()) with dbDisconnect(), or "
			               "duckdb::duckdb_shutdown(drv) to avoid this.");
		}
	}

	std::shared_ptr<T> get() const {
		if (precious_) {
			return precious_;
		} else {
			return disposable_.lock();
		}
	}

	std::shared_ptr<T> operator->() const {
		return get();
	}

	bool has() const {
		return !!get();
	}

	bool is_locked() const {
		return !!precious_;
	}

	void lock() {
		precious_ = get();
		disposable_.reset();
	}

	void unlock() {
		disposable_ = get();
		precious_.reset();
	}

	void reset() {
		precious_.reset();
		disposable_.reset();
	}

private:
	std::shared_ptr<T> precious_;
	std::weak_ptr<T> disposable_;
};

typedef DualWrapper<DBWrapper> DBWrapperDual;

typedef cpp11::external_pointer<DBWrapperDual> db_eptr_t;

struct ConnWrapper {
	ConnWrapper() = delete;
	ConnWrapper(std::shared_ptr<DBWrapper> db_p, ConvertOpts convert_opts_p)
	    : db(std::move(db_p)), convert_opts(std::move(convert_opts_p)) {
		conn = make_uniq<Connection>(*db->db);
	}
	std::shared_ptr<DBWrapper> db;
	duckdb::unique_ptr<Connection> conn;
	const ConvertOpts convert_opts;
};

void ConnDeleter(ConnWrapper *);
typedef cpp11::external_pointer<ConnWrapper, ConnDeleter> conn_eptr_t;

// Marks a stretch of R code that runs underneath a duckdb call, with the client
// context locked: a registered data frame or Arrow stream being scanned, the
// progress display. R may collect garbage there and run the finalizer of any
// duckdb object it still holds, and a prepared statement deallocates itself
// through ClientContext::RemovePreparedStatement(), which takes that same
// non-recursive lock. A statement a finalizer frees is parked instead, inside
// such a callback or not, and destroyed at the next entry point that is known
// to hold nothing; dbClearResult() destroys its statement at once.
class RCallbackScope {
public:
	RCallbackScope();
	~RCallbackScope();

	RCallbackScope(const RCallbackScope &) = delete;
	RCallbackScope &operator=(const RCallbackScope &) = delete;

	//! Whether a duckdb call is running R code right now
	static bool Active();
	//! Park an object that cannot be destroyed where we are:
	//! a statement, or a query result, which ends its query under the same lock
	template <class T>
	static void Defer(T object) {
		Park(duckdb::make_uniq<Parked<T>>(std::move(object)));
	}
	//! Destroy everything parked so far, in the order it was parked; a no-op while Active()
	static void Drain();

	struct ParkedBase {
		virtual ~ParkedBase() = default;
	};

private:
	template <class T>
	struct Parked : public ParkedBase {
		explicit Parked(T object_p) : object(std::move(object_p)) {
		}
		T object;
	};
	static void Park(duckdb::unique_ptr<ParkedBase> object);
};

//! Whether the calling thread is R's, the only one that may run R code (handbook/architecture/glue/threading/).
//! A task that binds a scan, and the fetch of a streaming result, can run on another thread.
bool OnRThread();
//! Records the calling thread as R's; called once, when R loads the package.
void RecordRThread();

struct RStatement {
	RStatement() = delete;
	RStatement(duckdb::unique_ptr<PreparedStatement> stmt_p, const std::shared_ptr<EnvironmentScanState> &scan_p,
	           SEXP env_p, const ConvertOpts &convert_opts_p)
	    : stmt(std::move(stmt_p)), environment_scan(scan_p), env(env_p), env_convert_opts(convert_opts_p) {
	}
	~RStatement();
	duckdb::unique_ptr<PreparedStatement> stmt;
	vector<Value> parameters;
	std::shared_ptr<EnvironmentScanState> environment_scan;
	// Protected by the statement external pointer, so a caller frame containing its
	// own result remains a collectable R cycle rather than a C++ preservation root.
	SEXP env;
	const ConvertOpts env_convert_opts;
};

typedef cpp11::external_pointer<RStatement> stmt_eptr_t;

struct RelationWrapper {
	RelationWrapper() = delete;
	RelationWrapper(duckdb::shared_ptr<Relation> rel_p, ConvertOpts convert_opts_)
	    : rel(std::move(rel_p)), convert_opts(std::move(convert_opts_)) {
	}
	duckdb::shared_ptr<Relation> rel;
	const ConvertOpts convert_opts;
};

typedef cpp11::external_pointer<RelationWrapper> rel_extptr_t;

typedef cpp11::external_pointer<ParsedExpression> expr_extptr_t;

// A streamed result of the Arrow route holds its connection's query open, and the engine refuses any other
// statement on that connection until it ends. A statement the glue starts ends it first, through EndOpenResults(),
// and the result reports that it was invalidated by another statement when it is read next
// (handbook/architecture/glue/objects/README.md).
class ROpenResult {
public:
	ROpenResult() = default;
	virtual ~ROpenResult() = default;
	// Registered by address, so never copied or moved
	ROpenResult(const ROpenResult &) = delete;
	ROpenResult &operator=(const ROpenResult &) = delete;
	//! Ends the result's query, for another statement on its connection
	virtual void EndForAnotherStatement() = 0;

	bool Invalidated() const {
		return invalidated;
	}

protected:
	//! Tracked for its connection's context until Untrack()
	void Track(ClientContext *context);
	void Untrack();
	bool invalidated = false;

private:
	friend void EndOpenResults(ClientContext &context);
	ClientContext *tracked_context = nullptr;
};

// Ends every open result of the Arrow route on the context, before the glue starts a statement there
void EndOpenResults(ClientContext &context);

// Pulls chunks from a query result and converts them to Arrow arrays of at most batch_size rows.
// A result that can be drained is streamed; any other is read from its collection.
class RArrowChunkSource : public ROpenResult {
public:
	explicit RArrowChunkSource(duckdb::unique_ptr<QueryResult> result, bool invalidated = false);
	explicit RArrowChunkSource(QueryResult &result);
	~RArrowChunkSource() override;

	void EndForAnotherStatement() override;

public:
	// The number of rows written to out, 0 at the end. Throws on an execution error
	idx_t FetchArray(idx_t batch_size, ArrowArray &out);
	void FetchSchema(ArrowSchema &out);
	optional_ptr<QueryResultStream<>> StreamResult() {
		return stream_result.get();
	}

private:
	void Initialize();
	bool LoadNextChunk();
	void Fail(ErrorData error);

private:
	duckdb::unique_ptr<QueryResult> owned_result;
	optional_ptr<QueryResult> result;
	duckdb::unique_ptr<QueryResultStream<>> stream_result;
	ClientProperties client_properties;
	vector<LogicalType> types;
	vector<string> names;
	unordered_map<idx_t, const duckdb::shared_ptr<ArrowTypeExtensionData>> extension_types;
	duckdb::unique_ptr<DataChunk> current_chunk;
	idx_t offset = 0;
	bool finished = false;
	//! The error of a read that failed, reported again by every later read
	ErrorData error;
};

// An Arrow C stream over a query result, converting on the consumer thread
struct RResultArrowStream {
	RResultArrowStream(duckdb::unique_ptr<QueryResult> result, idx_t batch_size, bool invalidated = false);

	ArrowArrayStream stream;
	RArrowChunkSource source;
	idx_t batch_size;
	ErrorData last_error;

private:
	static int GetSchema(ArrowArrayStream *stream, ArrowSchema *out);
	static int GetNext(ArrowArrayStream *stream, ArrowArray *out);
	static const char *GetLastError(ArrowArrayStream *stream);
	static void Release(ArrowArrayStream *stream);
};

// The engine's Arrow stream over a query result, behind one that reports a streaming result
// invalidated by another statement on its connection as an error, where the engine reports the end of the stream
// (handbook/usage/integrations/README.md).
struct RArrowArrayStreamWrapper {
	RArrowArrayStreamWrapper(duckdb::shared_ptr<ClientContext> context, duckdb::unique_ptr<QueryResult> result,
	                         idx_t batch_size, bool invalidated = false);

	ArrowArrayStream stream;
	// The engine's callbacks read the result's client context through a raw pointer,
	// which a streaming result lets go of once it has seen its end, and a disconnect frees.
	// Declared before `engine`, so the context outlives it.
	duckdb::shared_ptr<ClientContext> context;
	RResultArrowStream engine;
	ErrorData last_error;

private:
	static int GetSchema(ArrowArrayStream *stream, ArrowSchema *out);
	static int GetNext(ArrowArrayStream *stream, ArrowArray *out);
	static const char *GetLastError(ArrowArrayStream *stream);
	static void Release(ArrowArrayStream *stream);
	bool Invalidated();
	int ReportInvalidated();
};

// A query result for the Arrow route.
// Its columns stay after the result has been read to the end or handed over,
// for the Arrow schema and the empty batch that answer from then on (handbook/usage/integrations/README.md).
// The client properties point to the client context, which the result keeps alive itself,
// taken when the statement ran: a disconnect frees the connection's context,
// and the prepared statement only holds a weak reference to it.
struct RQueryResult : public ROpenResult {
	// A streamed result holds its connection's query open from here on, so it is tracked until it is handed on
	RQueryResult(duckdb::shared_ptr<ClientContext> context_p, duckdb::unique_ptr<QueryResult> result_p, bool streamed)
	    : context(std::move(context_p)), result(std::move(result_p)), types(result->GetTypes()),
	      names(IdentifiersToStrings(result->GetNames())), client_properties(result->client_properties) {
		if (streamed && context) {
			Track(context.get());
		}
	}

	~RQueryResult() override;

	void EndForAnotherStatement() override;
	//! Hands the result on, to a stream that tracks it from then on
	duckdb::unique_ptr<QueryResult> TakeResult() {
		Untrack();
		return std::move(result);
	}

	// Declared first, so the context outlives everything that reads it.
	duckdb::shared_ptr<ClientContext> context;
	duckdb::unique_ptr<QueryResult> result;
	duckdb::unique_ptr<RArrowArrayStreamWrapper> stream_wrapper;
	vector<LogicalType> types;
	vector<string> names;
	ClientProperties client_properties;
};

typedef cpp11::external_pointer<RQueryResult> rqry_eptr_t;

// internal
unique_ptr<TableRef> ArrowScanReplacement(ClientContext &context, ReplacementScanInput &input,
                                          optional_ptr<ReplacementScanData> data);

unique_ptr<TableRef> EnvironmentScanReplacement(ClientContext &context, ReplacementScanInput &input,
                                                optional_ptr<ReplacementScanData> data);

struct ReplacementDataDBWrapper : public ReplacementScanData {
	std::weak_ptr<DBWrapper> wrapper;
};

struct ReplacementDataEnvironmentScan : public ReplacementScanData {
	std::shared_ptr<EnvironmentScanState> state;
};

cpp11::strings StringsToSexp(vector<std::string> s);

static constexpr char R_STRING_TYPE_NAME[] = "r_string";

struct RStringsType {
	static LogicalType Get();
};

struct DataFrameScanFunction : public TableFunction {
	DataFrameScanFunction();
};

struct RStrings {
	SEXP secs; // Rf_mkChar
	SEXP mins;
	SEXP hours;
	SEXP days;
	SEXP weeks;
	SEXP POSIXct;
	SEXP POSIXt;
	SEXP UTC_str; // Rf_mkString
	SEXP Date_str;
	SEXP factor_str;
	SEXP dataframe_str;
	SEXP difftime_str;
	SEXP secs_str;
	SEXP arrow_str; // StringsToSexp
	SEXP duckdb_str;
	SEXP POSIXct_POSIXt_str;
	SEXP integer64_str;
	SEXP tbl_df_tbl_dataframe_str;
	SEXP wk_wkb_wk_vctr_str;
	SEXP vctrs_list_of_str;
	SEXP cxx_stdlib_libstdcxx_str;
	SEXP cxx_stdlib_libcxx_str;
	SEXP cxx_stdlib_unknown_str;
	SEXP enc2utf8_sym; // Rf_install
	SEXP ptype_sym;
	SEXP tzone_sym;
	SEXP units_sym;
	SEXP dim_sym;
	SEXP getNamespace_sym;
	SEXP Table__from_record_batches_sym;
	SEXP ImportSchema_sym;
	SEXP ImportRecordBatch_sym;
	SEXP ImportRecordBatchReader_sym;
	SEXP materialize_callback_sym;
	SEXP materialize_message_sym;
	SEXP get_progress_display_sym;
	SEXP duckdb_row_names_sym;
	SEXP duckdb_vector_sym;
	SEXP crs_sym;

	static const RStrings &get() {
		// On demand
		static RStrings strings;
		return strings;
	}

private:
	RStrings();
};

SEXP duckdb_execute_R_impl(QueryResult *result, const duckdb::ConvertOpts &convert_opts, SEXP class_);

} // namespace duckdb

// moved out of duckdb namespace for the time being (r-lib/cpp11#262)

duckdb::db_eptr_t rapi_startup(std::string, bool, cpp11::list, bool, bool);

void rapi_shutdown(duckdb::db_eptr_t);

duckdb::conn_eptr_t rapi_connect(duckdb::db_eptr_t);

void rapi_disconnect(duckdb::conn_eptr_t);

bool rapi_connection_valid(duckdb::conn_eptr_t);

cpp11::list rapi_prepare(duckdb::conn_eptr_t, std::string);

cpp11::list rapi_bind(duckdb::stmt_eptr_t, SEXP paramsexp, duckdb::ConvertOpts);

SEXP rapi_execute(duckdb::stmt_eptr_t, duckdb::ConvertOpts);

void rapi_release(duckdb::stmt_eptr_t);

void rapi_register_df(duckdb::conn_eptr_t, std::string, cpp11::data_frame, duckdb::ConvertOpts);

void rapi_unregister_df(duckdb::conn_eptr_t, std::string);

void rapi_register_arrow(duckdb::conn_eptr_t, SEXP namesexp, SEXP export_funsexp, SEXP valuesexp);

void rapi_unregister_arrow(duckdb::conn_eptr_t, SEXP namesexp);

SEXP rapi_execute_arrow(duckdb::rqry_eptr_t, int);

SEXP rapi_record_batch(duckdb::rqry_eptr_t, int);

cpp11::r_string rapi_ptr_to_str(SEXP extptr);

int duckdb_r_typeof(const duckdb::LogicalType &type, const duckdb::string &name, const char *caller);
SEXP duckdb_r_allocate(const duckdb::LogicalType &type, duckdb::idx_t nrows, const duckdb::string &name,
                       const duckdb::ConvertOpts &convert_opts, const char *caller);
void duckdb_r_df_decorate_impl(SEXP dest, SEXP rownames, SEXP class_);
void duckdb_r_df_decorate(SEXP dest, duckdb::idx_t nrows, SEXP class_ = R_NilValue);
void duckdb_r_decorate(const duckdb::LogicalType &type, SEXP dest, const duckdb::ConvertOpts &convert_opts);
void duckdb_r_transform(const duckdb::Vector &src_vec, SEXP dest, duckdb::idx_t dest_offset, duckdb::idx_t n,
                        const duckdb::ConvertOpts &convert_opts, const duckdb::string &name);

SEXP get_attrib(SEXP vec, SEXP name);

template <typename T, typename... ARGS>
cpp11::external_pointer<T> make_external(const std::string &rclass, ARGS &&...args) {
	auto extptr = cpp11::external_pointer<T>(new T(std::forward<ARGS>(args)...));
	((cpp11::sexp)extptr).attr("class") = rclass;
	return extptr;
}

// For factories that hand back an owning pointer rather than constructor arguments.
template <typename T, typename PTR>
cpp11::external_pointer<T> make_external_from(const std::string &rclass, PTR ptr) {
	auto extptr = cpp11::external_pointer<T>(ptr.release());
	((cpp11::sexp)extptr).attr("class") = rclass;
	return extptr;
}

template <typename T, typename... ARGS>
cpp11::external_pointer<T> make_external_prot(const std::string &rclass, SEXP prot, ARGS &&...args) {
	auto extptr = cpp11::external_pointer<T>(new T(std::forward<ARGS>(args)...), true, true, prot);
	((cpp11::sexp)extptr).attr("class") = rclass;
	return extptr;
}
