skip_if_not_installed("nanoarrow")

test_that("dbSendQueryArrow() resolves views over rebound R data frames", {
  con <- local_con(drv = duckdb(environment_scan = TRUE))

  x <- data.frame(a = 2L)
  dbExecute(con, "CREATE VIEW v AS SELECT * FROM x")

  query <- function() {
    res <- dbSendQueryArrow(con, "FROM v")
    on.exit(dbClearResult(res))
    as.data.frame(dbFetchArrowChunk(res))
  }
  expect_equal(query(), x)

  x <- data.frame(a = 7L)
  expect_equal(query(), x)
})

test_that("dbSendQueryArrow() returns a duckdb_result_arrow", {
  con <- local_con()
  dbExecute(con, "CREATE TABLE t (a INTEGER, b VARCHAR)")
  dbExecute(con, "INSERT INTO t VALUES (1, 'x'), (2, 'y')")

  res <- dbSendQueryArrow(con, "SELECT a, b FROM t")
  withr::defer(dbClearResult(res))

  expect_s4_class(res, "duckdb_result_arrow")
  expect_true(dbIsValid(res))
  expect_equal(dbGetStatement(res), "SELECT a, b FROM t")
})

test_that("dbColumnInfo() works before fetching", {
  con <- local_con()
  dbExecute(con, "CREATE TABLE t (a INTEGER, b VARCHAR)")

  res <- dbSendQueryArrow(con, "SELECT a, b FROM t")
  withr::defer(dbClearResult(res))

  info <- dbColumnInfo(res)
  expect_equal(info$name, c("a", "b"))
  expect_equal(info$type, c("integer", "character"))
})

test_that("dbHasCompleted() reports not-yet-completed before any fetch", {
  con <- local_con()
  dbExecute(con, "CREATE TABLE t (a INTEGER)")
  dbExecute(con, "INSERT INTO t VALUES (1)")

  res <- dbSendQueryArrow(con, "SELECT a FROM t")
  withr::defer(dbClearResult(res))

  expect_false(dbHasCompleted(res))
})

test_that("dbClearResult() invalidates and rejects further use", {
  con <- local_con()
  dbExecute(con, "CREATE TABLE t (a INTEGER)")

  res <- dbSendQueryArrow(con, "SELECT a FROM t")
  expect_true(dbIsValid(res))

  dbClearResult(res)
  expect_false(dbIsValid(res))
  expect_error(dbColumnInfo(res), "cleared")
  expect_error(dbGetStatement(res), "cleared")
  expect_warning(dbClearResult(res), "cleared already")
})

test_that("dbSendQueryArrow() does not materialize a large streaming query", {
  con <- local_con()

  # Should return promptly without allocating the full 1e7 rows
  start <- Sys.time()
  res <- dbSendQueryArrow(con, "SELECT * FROM range(10000000)")
  elapsed <- as.numeric(Sys.time() - start, units = "secs")
  withr::defer(dbClearResult(res))

  expect_lt(elapsed, 1)
  expect_true(dbIsValid(res))
})

test_that("dbSendQueryArrow() streams: an error late in the result waits for the fetch that reaches it", {
  con <- local_con()
  # One thread, so that the scan runs no further ahead than the stream buffers.
  dbExecute(con, "SET threads = 1")

  # A result run to completion fails here, in dbSendQueryArrow() itself.
  res <- dbSendQueryArrow(
    con,
    "SELECT CASE WHEN i < 5000000 THEN i ELSE error('late') END AS i
    FROM range(6000000) t(i)"
  )
  withr::defer(dbClearResult(res))

  expect_equal(dbFetchArrowChunk(res, chunk_size = 1024)$length, 1024L)
  expect_error(dbFetchArrowChunk(res, chunk_size = 6000000), "late")
})

test_that("a read that fails fails again on the next read, rather than ending the result", {
  con <- local_con()
  dbExecute(con, "SET threads = 1")

  res <- dbSendQueryArrow(
    con,
    "SELECT CASE WHEN i < 5000000 THEN i ELSE error('late') END AS i
    FROM range(6000000) t(i)"
  )
  withr::defer(dbClearResult(res))

  expect_error(dbFetchArrowChunk(res, chunk_size = 6000000), "late")
  expect_error(dbFetchArrowChunk(res, chunk_size = 6000000), "late")
  expect_false(dbHasCompleted(res))
})

test_that("a SELECT that writes runs to completion, so ending its stream early keeps its transaction", {
  con <- local_con()
  dbExecute(con, "CREATE TABLE t (x INTEGER)")
  dbExecute(con, "CREATE SEQUENCE s")

  dbBegin(con)
  dbExecute(con, "INSERT INTO t VALUES (42)")
  res <- dbSendQueryArrow(con, "SELECT nextval('s') AS v FROM range(1000000)")
  expect_equal(dbFetchArrowChunk(res, chunk_size = 10)$length, 10L)
  dbClearResult(res)
  dbCommit(con)

  expect_equal(dbGetQuery(con, "SELECT count(*) AS n FROM t")$n, 1)
  expect_equal(dbGetQuery(con, "SELECT nextval('s') AS v")$v, 1000001)
})

test_that("dbBind() with one row of parameters streams the Arrow result", {
  con <- local_con()
  dbExecute(con, "SET threads = 1")

  res <- dbSendQueryArrow(
    con,
    "SELECT CASE WHEN i < ? THEN i ELSE error('late') END AS i
    FROM range(6000000) t(i)"
  )
  withr::defer(dbClearResult(res))

  # A result run to completion fails here, in dbBind().
  dbBind(res, list(5000000))
  expect_equal(dbFetchArrowChunk(res, chunk_size = 1024)$length, 1024L)
  expect_error(dbFetchArrowChunk(res, chunk_size = 6000000), "late")
})

test_that("An exported Arrow stream keeps its context open for dbBind()", {
  con <- dbConnect(duckdb(shared_home = FALSE))
  withr::defer(if (dbIsValid(con)) dbDisconnect(con))
  res <- dbSendQueryArrow(con, "SELECT i FROM range(?::INTEGER) t(i)")
  withr::defer(dbClearResult(res))
  dbBind(res, list(10L))
  stream <- dbFetchArrow(res, chunk_size = 2L)
  withr::defer(nanoarrow::nanoarrow_pointer_release(stream))

  dbDisconnect(con)
  dbBind(res, list(20L))
  expect_equal(nrow(as.data.frame(dbFetchArrowChunk(res))), 20L)
})

test_that("An exported Arrow stream keeps environment scans available to dbBind()", {
  con <- dbConnect(duckdb(environment_scan = TRUE, shared_home = FALSE))
  withr::defer(if (dbIsValid(con)) dbDisconnect(con))
  x <- data.frame(a = 2L)
  dbExecute(con, "CREATE VIEW v AS SELECT * FROM x")
  res <- dbSendQueryArrow(con, "SELECT a + ?::INTEGER AS a FROM v")
  withr::defer(dbClearResult(res))
  dbBind(res, list(1L))
  stream <- dbFetchArrow(res)
  withr::defer(nanoarrow::nanoarrow_pointer_release(stream))

  dbDisconnect(con)
  x <- data.frame(a = 7L)
  dbBind(res, list(2L))
  expect_equal(as.data.frame(dbFetchArrowChunk(res)), data.frame(a = 9L))
})

test_that("a timeout is reported on every read, not as an invalidation by another statement", {
  con <- local_con()
  dbExecute(con, "SET threads = 1")
  dbExecute(con, "SET max_execution_time = 300")

  res <- dbSendQueryArrow(
    con,
    "SELECT count(*) AS n FROM range(300000000) a, range(1000) b"
  )
  withr::defer(dbClearResult(res))

  expect_error(
    dbFetchArrowChunk(res, chunk_size = 10),
    "maximum execution time"
  )
  expect_error(
    dbFetchArrowChunk(res, chunk_size = 10),
    "maximum execution time"
  )
})

test_that("dbClearResult() ends the query of a stream not read to the end", {
  drv <- duckdb()
  con <- dbConnect(drv)
  other <- dbConnect(drv)
  on.exit({
    dbDisconnect(other)
    dbDisconnect(con, shutdown = TRUE)
  })
  memory <- function() {
    dbGetQuery(
      other,
      "SELECT sum(memory_usage_bytes) AS m FROM duckdb_memory()"
    )$m
  }

  # The sort holds every row before the first one arrives.
  res <- dbSendQueryArrow(
    con,
    "SELECT i FROM range(1000000) t(i) ORDER BY i DESC"
  )
  expect_equal(dbFetchArrowChunk(res, chunk_size = 10)$length, 10L)
  held <- memory()
  expect_gt(held, 0)

  dbClearResult(res)
  expect_lt(memory(), held / 10)
})
