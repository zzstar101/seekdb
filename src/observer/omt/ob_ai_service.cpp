/*
 * Copyright (c) 2025 OceanBase.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define USING_LOG_PREFIX SERVER_OMT
#include "ob_ai_service.h"
#include "observer/ai_service/ob_ai_service_executor.h"
#include "sql/privilege_check/ob_ai_model_priv_util.h"
#include "sql/session/ob_sql_session_info.h"
#include "sql/engine/ob_exec_context.h"
#include "sql/engine/expr/ob_expr_uuid.h"
#include "observer/ob_inner_sql_connection.h"
#include "share/schema/ob_schema_getter_guard.h"
#include "share/schema/ob_latest_schema_guard.h"
#include "share/schema/ob_table_schema.h"
#include "share/schema/ob_schema_utils.h"
#include "share/schema/ob_ai_column_schema.h"
#include "share/inner_table/ob_inner_table_schema_constants.h"
#include "rust/config.h"
#include "lib/string/ob_sql_string.h"
#include <algorithm>

using namespace oceanbase::share;
using namespace oceanbase::common;
namespace oceanbase
{
namespace omt
{

namespace
{

static const int64_t AI_WORKER_RECOVERY_SCAN_US = 60 * 1000 * 1000;
static const int64_t AI_WORKER_STARTUP_RETRY_US = 200 * 1000;
static const int64_t AI_WORKER_LEASE_SECONDS = 300;
static const int64_t AI_WORKER_MIN_THREAD_COUNT = 1;
static const int64_t AI_WORKER_MAX_THREAD_COUNT = 64;
static const int64_t AI_WORKER_MAX_RESULT_HEX_BYTES = 32 * 1024 * 1024;
static const int64_t AI_WORKER_METADATA_QUERY_TIMEOUT_US = 1000 * 1000;
static const int64_t AI_WORKER_BATCH_SCAN_LIMIT = 128;
static const int64_t AI_WORKER_BATCH_MAX_GROUPS = 64;
static const int64_t AI_WORKER_WRITEBACK_CHUNK = 16;
static const int64_t AI_WORKER_BATCH_SQL_MAX_BYTES = 256 * 1024;
static const int64_t AI_WORKER_LOCAL_CONFLICT_RETRIES = 8;

static const char *AI_TASK_TABLE_ID = "table_id";
static const char *AI_TASK_COLUMN_ID = "column_id";
static const char *AI_TASK_REQUEST_ID = "request_id";
static const char *AI_TASK_ROWKEY_PREDICATE = "rowkey_predicate";
static const char *AI_TASK_SPEC_VERSION = "spec_version";
static const char *AI_TASK_STATE = "state";
static const char *AI_TASK_RETRY_COUNT = "retry_count";
static const char *AI_TASK_ELIGIBLE_TS = "eligible_ts";
static const char *AI_TASK_LEASE_TOKEN = "lease_token";
static const char *AI_TASK_LAST_ERROR_CODE = "last_error_code";
static const char *AI_TASK_LAST_ERROR_MESSAGE = "last_error_message";
static const char *AI_TASK_GMT_MODIFIED = "gmt_modified";

struct ObAIWorkerTaskResult
{
  ObAIWorkerTaskResult()
      : column_id_(OB_INVALID_ID), stale_(false), is_null_(false), schema_(NULL), retry_count_(0), eval_ret_(OB_SUCCESS), result_hex_()
  {}
  uint64_t column_id_;
  bool stale_;
  bool is_null_;
  const schema::ObAIColumnSchema *schema_;
  int64_t retry_count_;
  int eval_ret_;
  ObString result_hex_;
  TO_STRING_KV(KP_(schema), K_(is_null), K_(retry_count), K_(eval_ret),
               "result_hex_length", result_hex_.length());
};

struct ObAIWorkerTaskGroup
{
  ObAIWorkerTaskGroup()
      : request_hex_(), rowkey_predicate_(), tasks_()
  {}
  ObString request_hex_;
  ObString rowkey_predicate_;
  ObSEArray<ObAIWorkerTaskResult, 4> tasks_;
};

class ObAIWorkerTaskGroupList
{
public:
  ObAIWorkerTaskGroupList() : groups_() {}
  ~ObAIWorkerTaskGroupList() { reset(); }
  void reset()
  {
    for (int64_t i = 0; i < groups_.count(); ++i) {
      if (OB_NOT_NULL(groups_.at(i))) {
        groups_.at(i)->~ObAIWorkerTaskGroup();
      }
    }
    groups_.reset();
  }
  int push_back(ObAIWorkerTaskGroup *group) { return groups_.push_back(group); }
  int64_t count() const { return groups_.count(); }
  bool empty() const { return groups_.empty(); }
  ObAIWorkerTaskGroup *at(int64_t idx) { return groups_.at(idx); }
  const ObAIWorkerTaskGroup *at(int64_t idx) const { return groups_.at(idx); }
private:
  ObSEArray<ObAIWorkerTaskGroup *, 64> groups_;
  DISALLOW_COPY_AND_ASSIGN(ObAIWorkerTaskGroupList);
};

struct ObAIWorkerTaskRef
{
  ObAIWorkerTaskRef() : group_idx_(0), task_idx_(0) {}
  ObAIWorkerTaskRef(int64_t group_idx, int64_t task_idx)
      : group_idx_(group_idx), task_idx_(task_idx)
  {}
  int64_t group_idx_;
  int64_t task_idx_;
};

bool is_transient_writeback_conflict(const int err)
{
  return OB_TRY_LOCK_ROW_CONFLICT == err
      || OB_ERR_EXCLUSIVE_LOCK_CONFLICT == err
      || OB_TRANSACTION_SET_VIOLATION == err
      || OB_DEAD_LOCK == err
      || OB_TRANS_KILLED == err
      || OB_TIMEOUT == err
      || OB_SCHEMA_EAGAIN == err;
}

int append_ai_identifier(ObSqlString &sql, const ObString &identifier)
{
  int ret = OB_SUCCESS;
  if (OB_FAIL(sql.append("`"))) {
    LOG_WARN("failed to append identifier prefix", K(ret));
  }
  for (int64_t i = 0; OB_SUCC(ret) && i < identifier.length(); ++i) {
    if ('`' == identifier.ptr()[i]) {
      if (OB_FAIL(sql.append("``"))) {
        LOG_WARN("failed to escape identifier", K(ret), K(identifier));
      }
    } else if (OB_FAIL(sql.append(identifier.ptr() + i, 1))) {
      LOG_WARN("failed to append identifier", K(ret), K(identifier));
    }
  }
  if (OB_SUCC(ret) && OB_FAIL(sql.append("`"))) {
    LOG_WARN("failed to append identifier suffix", K(ret));
  }
  return ret;
}

int append_ai_qualified_table(ObSqlString &sql,
                              const ObString &database_name,
                              const ObString &table_name)
{
  int ret = OB_SUCCESS;
  if (OB_FAIL(append_ai_identifier(sql, database_name))) {
    LOG_WARN("failed to append database identifier", K(ret), K(database_name));
  } else if (OB_FAIL(sql.append("."))) {
    LOG_WARN("failed to append qualified table delimiter", K(ret));
  } else if (OB_FAIL(append_ai_identifier(sql, table_name))) {
    LOG_WARN("failed to append table identifier", K(ret), K(table_name));
  }
  return ret;
}

int append_ai_task_table(ObSqlString &sql)
{
  return append_ai_qualified_table(
      sql, ObString::make_string(OB_SYS_DATABASE_NAME),
      ObString::make_string(OB_ALL_AI_COLUMN_TASK_TNAME));
}

bool is_ai_hex_string(const ObString &value, const int64_t expected_len)
{
  bool valid = value.length() == expected_len;
  for (int64_t i = 0; valid && i < value.length(); ++i) {
    const char c = value.ptr()[i];
    valid = ('0' <= c && c <= '9')
        || ('a' <= c && c <= 'f')
        || ('A' <= c && c <= 'F');
  }
  return valid;
}

bool is_ai_hex_value(const ObString &value)
{
  bool valid = 0 == value.length() % 2;
  for (int64_t i = 0; valid && i < value.length(); ++i) {
    const char c = value.ptr()[i];
    valid = ('0' <= c && c <= '9')
        || ('a' <= c && c <= 'f')
        || ('A' <= c && c <= 'F');
  }
  return valid;
}

int generate_ai_lease_id(char (&lease_hex)[33])
{
  int ret = OB_SUCCESS;
  char uuid[sql::UuidCommon::LENGTH_UUID + 1] = {'\0'};
  int64_t pos = 0;
  if (OB_FAIL(sql::ObExprUuid::gen_server_uuid(
          uuid, sql::UuidCommon::LENGTH_UUID))) {
    LOG_WARN("failed to generate AI worker lease UUID", K(ret));
  } else {
    for (int64_t i = 0; i < sql::UuidCommon::LENGTH_UUID; ++i) {
      if ('-' != uuid[i]) {
        if (pos >= 32) {
          ret = OB_ERR_UNEXPECTED;
          break;
        }
        lease_hex[pos++] = uuid[i];
      }
    }
    if (OB_SUCC(ret) && 32 != pos) {
      ret = OB_ERR_UNEXPECTED;
      LOG_WARN("AI worker lease UUID has unexpected length", K(ret), K(pos));
    } else if (OB_SUCC(ret)) {
      lease_hex[pos] = '\0';
    }
  }
  return ret;
}

int append_ai_task_group_predicate(ObSqlString &sql,
                                   const uint64_t table_id,
                                   const ObString &request_hex)
{
  int ret = OB_SUCCESS;
  if (!is_ai_hex_string(request_hex, 32)) {
    ret = OB_INVALID_ARGUMENT;
    LOG_WARN("invalid AI task request id", K(ret), K(request_hex));
  } else if (OB_FAIL(sql.append_fmt("`%s` = %lu AND `%s` = X'%.*s'",
                                    AI_TASK_TABLE_ID, table_id,
                                    AI_TASK_REQUEST_ID,
                                    request_hex.length(),
                                    request_hex.ptr()))) {
    LOG_WARN("failed to append AI task group predicate", K(ret));
  }
  return ret;
}

int finish_ai_worker_transaction(observer::ObInnerSQLConnection &conn,
                                 const int work_ret,
                                 bool *rollback_failed = NULL)
{
  int ret = work_ret;
  if (OB_NOT_NULL(rollback_failed)) {
    *rollback_failed = false;
  }
  if (OB_SUCCESS == work_ret) {
    if (OB_FAIL(conn.commit())) {
      LOG_WARN("failed to commit AI worker transaction", K(ret));
    }
  } else {
    const int rollback_ret = conn.rollback();
    if (OB_SUCCESS != rollback_ret) {
      if (OB_NOT_NULL(rollback_failed)) {
        *rollback_failed = true;
      }
      LOG_WARN("failed to rollback AI worker transaction", K(rollback_ret),
               K(work_ret));
    }
  }
  if (conn.get_session().get_in_transaction()) {
    if (OB_NOT_NULL(rollback_failed)) {
      *rollback_failed = true;
    }
    if (OB_SUCC(ret)) {
      ret = OB_ERR_UNEXPECTED;
    }
    LOG_WARN("AI worker session remained in transaction after finish", K(ret));
  }
  return ret;
}

class ObAIEvalSessionGuard
{
public:
  explicit ObAIEvalSessionGuard(observer::ObInnerSQLConnection &conn)
    : conn_(conn),
      orig_sql_mode_(conn.get_session().get_sql_mode()),
      orig_tz_buf_{'\0'},
      orig_tz_len_(0),
      tz_modified_(false)
  {
    ObString cur_tz;
    if (OB_SUCCESS == conn_.get_session().get_sys_variable(share::SYS_VAR_TIME_ZONE, cur_tz)
        && !cur_tz.empty()
        && cur_tz.length() < static_cast<int32_t>(sizeof(orig_tz_buf_))) {
      MEMCPY(orig_tz_buf_, cur_tz.ptr(), cur_tz.length());
      orig_tz_len_ = cur_tz.length();
    }
  }

  int apply(const ObSQLMode sql_mode, const ObString &time_zone)
  {
    int ret = OB_SUCCESS;
    conn_.get_session().set_sql_mode(sql_mode);
    if (!time_zone.empty()) {
      if (OB_FAIL(conn_.set_session_variable(ObString::make_string("time_zone"), time_zone))) {
        LOG_WARN("failed to restore AI expression time zone", K(ret), K(time_zone));
      } else {
        tz_modified_ = true;
      }
    }
    return ret;
  }

  ~ObAIEvalSessionGuard()
  {
    conn_.get_session().set_sql_mode(orig_sql_mode_);
    if (tz_modified_ && orig_tz_len_ > 0) {
      (void)conn_.set_session_variable(
          ObString::make_string("time_zone"), ObString(orig_tz_len_, orig_tz_buf_));
    }
  }

private:
  observer::ObInnerSQLConnection &conn_;
  ObSQLMode orig_sql_mode_;
  char orig_tz_buf_[128];
  int32_t orig_tz_len_;
  bool tz_modified_;
};

int append_ai_request_in_list(ObSqlString &sql, const ObIArray<ObString> &request_hexes)
{
  int ret = OB_SUCCESS;
  if (request_hexes.empty()) {
    ret = OB_INVALID_ARGUMENT;
  } else if (OB_FAIL(sql.append("("))) {
  }
  for (int64_t i = 0; OB_SUCC(ret) && i < request_hexes.count(); ++i) {
    const ObString &req = request_hexes.at(i);
    if (!is_ai_hex_string(req, 32)) {
      ret = OB_INVALID_ARGUMENT;
      LOG_WARN("invalid AI task request id in batch", K(ret), K(req));
    } else if (i > 0 && OB_FAIL(sql.append(", "))) {
    } else if (OB_FAIL(sql.append_fmt("X'%.*s'", req.length(), req.ptr()))) {
    }
  }
  if (OB_SUCC(ret) && OB_FAIL(sql.append(")"))) {
  }
  return ret;
}

int reclaim_orphaned_running_tasks(observer::ObInnerSQLConnection &conn)
{
  int ret = OB_SUCCESS;
  int64_t affected_rows = 0;
  ObSqlString sql;
  if (OB_FAIL(sql.append("UPDATE "))) {
  } else if (OB_FAIL(append_ai_task_table(sql))) {
  } else if (OB_FAIL(sql.append_fmt(
                 " SET `%s` = %d, `%s` = NULL, `%s` = NOW(6), `%s` = NOW(6)"
                 " WHERE `%s` = %d",
                 AI_TASK_STATE,
                 static_cast<int>(schema::AI_COLUMN_TASK_STATE_PENDING),
                 AI_TASK_LEASE_TOKEN, AI_TASK_ELIGIBLE_TS, AI_TASK_GMT_MODIFIED,
                 AI_TASK_STATE,
                 static_cast<int>(schema::AI_COLUMN_TASK_STATE_RUNNING)))) {
  } else if (OB_FAIL(conn.start_transaction())) {
    LOG_WARN("failed to start startup AI task recovery transaction", K(ret));
  } else {
    conn.get_session().set_table_name_hidden(false);
    if (OB_FAIL(conn.execute_write(sql.string(), affected_rows))) {
      LOG_WARN("failed to reclaim orphaned running AI tasks on startup", K(ret));
    }
    ret = finish_ai_worker_transaction(conn, ret);
    if (OB_SUCC(ret) && affected_rows > 0) {
      LOG_INFO("reclaimed orphaned running AI column tasks after restart", K(affected_rows));
    }
  }
  return ret;
}

struct ScopedPlanCacheBypass
{
  explicit ScopedPlanCacheBypass(sql::ObSQLSessionInfo &session)
      : session_(session), prev_(session.get_local_ob_enable_plan_cache())
  {
    session_.set_local_ob_enable_plan_cache(false);
  }
  ~ScopedPlanCacheBypass()
  {
    session_.set_local_ob_enable_plan_cache(prev_);
  }
  sql::ObSQLSessionInfo &session_;
  bool prev_;
};

int claim_ai_task_batch(observer::ObInnerSQLConnection &conn,
                        ObIAllocator &allocator,
                        uint64_t &table_id,
                        ObIArray<ObString> &claimed_requests,
                        char (&lease_hex)[33],
                        bool &claimed,
                        int64_t &next_wait_us)
{
  int ret = OB_SUCCESS;
  ObSqlString sql;
  table_id = OB_INVALID_ID;
  claimed_requests.reset();
  claimed = false;
  next_wait_us = AI_WORKER_RECOVERY_SCAN_US;

  conn.set_user_timeout(AI_WORKER_METADATA_QUERY_TIMEOUT_US);
  DEFER(conn.set_user_timeout(0));
  conn.get_session().set_table_name_hidden(false);
  if (OB_FAIL(sql.append_fmt(
          "SELECT `%s` AS __ai_table_id, HEX(`%s`) AS __ai_request FROM ",
          AI_TASK_TABLE_ID, AI_TASK_REQUEST_ID))) {
  } else if (OB_FAIL(append_ai_task_table(sql))) {
  } else if (OB_FAIL(sql.append_fmt(
                 " WHERE `%s` IN (%d, %d, %d) AND `%s` <= NOW(6) LIMIT %ld",
                 AI_TASK_STATE,
                 static_cast<int>(schema::AI_COLUMN_TASK_STATE_PENDING),
                 static_cast<int>(schema::AI_COLUMN_TASK_STATE_RETRY),
                 static_cast<int>(schema::AI_COLUMN_TASK_STATE_RUNNING),
                 AI_TASK_ELIGIBLE_TS, AI_WORKER_BATCH_SCAN_LIMIT))) {
  } else {
    ObISQLClient::ReadResult read_result;
    sqlclient::ObMySQLResult *result = NULL;
    if (OB_FAIL(conn.execute_read(sql.string(), read_result))) {
      LOG_WARN("failed to scan eligible AI tasks", K(ret));
    } else if (OB_ISNULL(result = read_result.get_result())) {
      ret = OB_ERR_UNEXPECTED;
    } else {
      int next_ret = OB_SUCCESS;
      while (OB_SUCC(ret) && claimed_requests.count() < AI_WORKER_BATCH_MAX_GROUPS
             && OB_SUCCESS == (next_ret = result->next())) {
        int64_t row_table_id = OB_INVALID_ID;
        ObString row_req;
        if (OB_FAIL(result->get_int("__ai_table_id", row_table_id))) {
        } else if (row_table_id <= 0) {
          ret = OB_ERR_UNEXPECTED;
        } else if (OB_FAIL(result->get_varchar("__ai_request", row_req))) {
        } else if (!is_ai_hex_string(row_req, 32)) {
          ret = OB_ERR_UNEXPECTED;
        } else {
          const uint64_t tid = static_cast<uint64_t>(row_table_id);
          if (OB_INVALID_ID == table_id) {
            table_id = tid;
          }
          if (tid == table_id) {
            bool dup = false;
            for (int64_t i = 0; i < claimed_requests.count(); ++i) {
              if (0 == claimed_requests.at(i).case_compare(row_req)) {
                dup = true;
                break;
              }
            }
            if (!dup) {
              ObString req_copy;
              if (OB_FAIL(ob_write_string(allocator, row_req, req_copy))) {
              } else if (OB_FAIL(claimed_requests.push_back(req_copy))) {
              }
            }
          }
        }
      }
      if (OB_SUCC(ret) && OB_ITER_END != next_ret && claimed_requests.count() < AI_WORKER_BATCH_MAX_GROUPS) {
        ret = next_ret;
      }
    }
  }

  if (OB_SUCC(ret) && claimed_requests.empty()) {
    // No task is currently eligible; check when the earliest future task becomes eligible.
    ObSqlString wait_sql;
    ObISQLClient::ReadResult wait_read;
    sqlclient::ObMySQLResult *wait_res = NULL;
    if (OB_FAIL(wait_sql.append_fmt(
            "SELECT MIN(TIMESTAMPDIFF(MICROSECOND, NOW(6), `%s`)) AS __ai_wait_us FROM ",
            AI_TASK_ELIGIBLE_TS))) {
    } else if (OB_FAIL(append_ai_task_table(wait_sql))) {
    } else if (OB_FAIL(wait_sql.append_fmt(
                   " WHERE `%s` IN (%d, %d, %d)",
                   AI_TASK_STATE,
                   static_cast<int>(schema::AI_COLUMN_TASK_STATE_PENDING),
                   static_cast<int>(schema::AI_COLUMN_TASK_STATE_RETRY),
                   static_cast<int>(schema::AI_COLUMN_TASK_STATE_RUNNING)))) {
    } else if (OB_FAIL(conn.execute_read(wait_sql.string(), wait_read))) {
      LOG_WARN("failed to query next AI task eligible delay", K(ret));
    } else if (OB_ISNULL(wait_res = wait_read.get_result())) {
      ret = OB_ERR_UNEXPECTED;
    } else if (OB_FAIL(wait_res->next())) {
      if (OB_ITER_END == ret) {
        ret = OB_SUCCESS;
      }
    } else {
      int64_t wait_us = 0;
      const int get_ret = wait_res->get_int("__ai_wait_us", wait_us);
      if (OB_ERR_NULL_VALUE == get_ret) {
        next_wait_us = AI_WORKER_RECOVERY_SCAN_US;
      } else if (OB_SUCCESS != get_ret) {
        ret = get_ret;
      } else if (wait_us <= 0) {
        next_wait_us = 1000;
      } else {
        next_wait_us = std::min<int64_t>(AI_WORKER_RECOVERY_SCAN_US, wait_us);
      }
    }
    return ret;
  }

  if (OB_SUCC(ret)) {
    ScopedPlanCacheBypass pc_bypass(conn.get_session());
    ObSqlString claim_sql;
    int64_t affected_rows = 0;
    if (OB_FAIL(generate_ai_lease_id(lease_hex))) {
    } else if (OB_FAIL(claim_sql.append("UPDATE "))) {
    } else if (OB_FAIL(append_ai_task_table(claim_sql))) {
    } else if (OB_FAIL(claim_sql.append_fmt(
                   " SET `%s` = %d, `%s` = X'%s',"
                   " `%s` = DATE_ADD(NOW(6), INTERVAL %ld SECOND),"
                   " `%s` = NOW(6) WHERE `%s` = %lu AND `%s` IN ",
                   AI_TASK_STATE,
                   static_cast<int>(schema::AI_COLUMN_TASK_STATE_RUNNING),
                   AI_TASK_LEASE_TOKEN, lease_hex,
                   AI_TASK_ELIGIBLE_TS, AI_WORKER_LEASE_SECONDS,
                   AI_TASK_GMT_MODIFIED,
                   AI_TASK_TABLE_ID, table_id, AI_TASK_REQUEST_ID))) {
    } else if (OB_FAIL(append_ai_request_in_list(claim_sql, claimed_requests))) {
    } else if (OB_FAIL(claim_sql.append_fmt(
                   " AND `%s` <= NOW(6) AND `%s` IN (%d, %d, %d)",
                   AI_TASK_ELIGIBLE_TS, AI_TASK_STATE,
                   static_cast<int>(schema::AI_COLUMN_TASK_STATE_PENDING),
                   static_cast<int>(schema::AI_COLUMN_TASK_STATE_RETRY),
                   static_cast<int>(schema::AI_COLUMN_TASK_STATE_RUNNING)))) {
    } else if (OB_FAIL(conn.start_transaction())) {
      LOG_WARN("failed to start AI task batch claim transaction", K(ret));
    } else {
      conn.get_session().set_table_name_hidden(false);
      if (OB_FAIL(conn.execute_write(claim_sql.string(), affected_rows))) {
        LOG_WARN("failed to claim AI task batch", K(ret), K(table_id));
      } else {
        claimed = affected_rows > 0;
      }
      ret = finish_ai_worker_transaction(conn, ret);
      if (OB_FAIL(ret)) {
        claimed = false;
      } else if (!claimed) {
        // Scanned rows were concurrently updated/deleted before claim; rescan promptly.
        next_wait_us = 1000;
      }
    }
  }
  return ret;
}

int delete_claimed_ai_task_batch(observer::ObInnerSQLConnection &conn,
                                 const uint64_t table_id,
                                 const ObIArray<ObString> &claimed_requests,
                                 const char *lease_hex)
{
  int ret = OB_SUCCESS;
  int64_t affected_rows = 0;
  ObSqlString sql;
  if (OB_FAIL(sql.append("DELETE FROM "))) {
  } else if (OB_FAIL(append_ai_task_table(sql))) {
  } else if (OB_FAIL(sql.append_fmt(" WHERE `%s` = %lu AND `%s` IN ",
                                    AI_TASK_TABLE_ID, table_id, AI_TASK_REQUEST_ID))) {
  } else if (OB_FAIL(append_ai_request_in_list(sql, claimed_requests))) {
  } else if (OB_FAIL(sql.append_fmt(" AND `%s` = X'%s'", AI_TASK_LEASE_TOKEN, lease_hex))) {
  } else if (OB_FAIL(conn.start_transaction())) {
  } else {
    conn.get_session().set_table_name_hidden(false);
    if (OB_FAIL(conn.execute_write(sql.string(), affected_rows))) {
      LOG_WARN("failed to remove stale claimed AI task batch", K(ret), K(table_id));
    }
    ret = finish_ai_worker_transaction(conn, ret);
  }
  return ret;
}

int fetch_claimed_ai_task_groups(observer::ObInnerSQLConnection &conn,
                                 ObIAllocator &allocator,
                                 const schema::ObTableSchema &base_schema,
                                 const uint64_t table_id,
                                 const ObIArray<ObString> &claimed_requests,
                                 const char *lease_hex,
                                 ObAIWorkerTaskGroupList &groups)
{
  int ret = OB_SUCCESS;
  ObSqlString sql;
  groups.reset();
  if (OB_FAIL(sql.append_fmt(
          "SELECT HEX(`%s`) AS __ai_request, `%s` AS __ai_rowkey,"
          " `%s` AS __ai_column_id, `%s` AS __ai_spec_version,"
          " `%s` AS __ai_retry_count FROM ",
          AI_TASK_REQUEST_ID, AI_TASK_ROWKEY_PREDICATE,
          AI_TASK_COLUMN_ID, AI_TASK_SPEC_VERSION, AI_TASK_RETRY_COUNT))) {
  } else if (OB_FAIL(append_ai_task_table(sql))) {
  } else if (OB_FAIL(sql.append_fmt(" WHERE `%s` = %lu AND `%s` IN ",
                                    AI_TASK_TABLE_ID, table_id, AI_TASK_REQUEST_ID))) {
  } else if (OB_FAIL(append_ai_request_in_list(sql, claimed_requests))) {
  } else if (OB_FAIL(sql.append_fmt(
                 " AND `%s` = %d AND `%s` = X'%s' ORDER BY `%s`, `%s`",
                 AI_TASK_STATE,
                 static_cast<int>(schema::AI_COLUMN_TASK_STATE_RUNNING),
                 AI_TASK_LEASE_TOKEN, lease_hex,
                 AI_TASK_REQUEST_ID, AI_TASK_COLUMN_ID))) {
  } else {
    ObISQLClient::ReadResult read_result;
    sqlclient::ObMySQLResult *result = NULL;
    conn.get_session().set_table_name_hidden(false);
    if (OB_FAIL(conn.execute_read(sql.string(), read_result))) {
      LOG_WARN("failed to fetch claimed AI task batch", K(ret), K(table_id));
    } else if (OB_ISNULL(result = read_result.get_result())) {
      ret = OB_ERR_UNEXPECTED;
    } else {
      int next_ret = OB_SUCCESS;
      while (OB_SUCC(ret) && OB_SUCCESS == (next_ret = result->next())) {
        ObString req_val;
        ObString rowkey_val;
        int64_t column_id = OB_INVALID_ID;
        int64_t spec_version = 0;
        ObAIWorkerTaskResult task;
        if (OB_FAIL(result->get_varchar("__ai_request", req_val))) {
        } else if (!is_ai_hex_string(req_val, 32)) {
          ret = OB_ERR_UNEXPECTED;
        } else if (OB_FAIL(result->get_varchar("__ai_rowkey", rowkey_val))) {
        } else if (OB_FAIL(result->get_int("__ai_column_id", column_id))) {
        } else if (OB_FAIL(result->get_int("__ai_spec_version", spec_version))) {
        } else if (column_id <= 0 || spec_version < 0) {
          ret = OB_ERR_UNEXPECTED;
        } else if (OB_FAIL(result->get_int("__ai_retry_count", task.retry_count_))) {
        } else {
          task.column_id_ = static_cast<uint64_t>(column_id);
          task.schema_ = base_schema.get_ai_column_schema(task.column_id_);
          task.stale_ = OB_ISNULL(task.schema_) || task.schema_->get_spec_version() != spec_version;
          if (groups.empty()
              || 0 != groups.at(groups.count() - 1)->request_hex_.case_compare(req_val)) {
            ObAIWorkerTaskGroup *new_group = OB_NEWx(ObAIWorkerTaskGroup, &allocator);
            if (OB_ISNULL(new_group)) {
              ret = OB_ALLOCATE_MEMORY_FAILED;
            } else if (OB_FAIL(ob_write_string(allocator, req_val, new_group->request_hex_))) {
              new_group->~ObAIWorkerTaskGroup();
            } else if (OB_FAIL(ob_write_string(allocator, rowkey_val, new_group->rowkey_predicate_))) {
              new_group->~ObAIWorkerTaskGroup();
            } else if (OB_FAIL(groups.push_back(new_group))) {
              new_group->~ObAIWorkerTaskGroup();
            }
          }
          if (OB_SUCC(ret)) {
            ObAIWorkerTaskGroup &cur_group = *groups.at(groups.count() - 1);
            if (cur_group.tasks_.count() >= OB_MAX_COLUMN_NUMBER) {
              ret = OB_ERR_UNEXPECTED;
            } else if (OB_FAIL(cur_group.tasks_.push_back(task))) {
            }
          }
        }
      }
      if (OB_SUCC(ret) && OB_ITER_END != next_ret) {
        ret = next_ret;
      }
    }
  }
  return ret;
}

int evaluate_ai_task(observer::ObInnerSQLConnection &conn,
                     ObIAllocator &allocator,
                     const schema::ObDatabaseSchema &database_schema,
                     const schema::ObTableSchema &base_schema,
                     const ObString &rowkey_predicate,
                     const ObString &request_hex,
                     int64_t &total_result_hex_bytes,
                     ObAIWorkerTaskResult &task,
                     bool &stale)
{
  int ret = OB_SUCCESS;
  ObSqlString sql;
  stale = false;
  if (OB_ISNULL(task.schema_)) {
    ret = OB_INVALID_ARGUMENT;
  }
  const schema::ObColumnSchemaV2 *request_column = OB_SUCC(ret)
      ? base_schema.get_column_schema(task.schema_->get_request_column_id())
      : NULL;
  const schema::ObColumnSchemaV2 *spec_column = OB_SUCC(ret)
      ? base_schema.get_column_schema(task.schema_->get_result_spec_column_id())
      : NULL;
  const schema::ObColumnSchemaV2 *state_column = OB_SUCC(ret)
      ? base_schema.get_column_schema(task.schema_->get_state_column_id())
      : NULL;
  if (OB_SUCC(ret) && (OB_ISNULL(request_column)
                       || OB_ISNULL(spec_column)
                       || OB_ISNULL(state_column)
                       || task.schema_->get_normalized_expr().empty())) {
    ret = OB_ERR_UNEXPECTED;
    LOG_WARN("AI column evaluation metadata is incomplete", K(ret),
             KPC(task.schema_), KP(request_column), KP(spec_column),
             KP(state_column));
  } else if (OB_SUCC(ret)
             && OB_FAIL(sql.append_fmt(
                    "SELECT HEX((%.*s)) AS __ai_result FROM ",
                    task.schema_->get_normalized_expr().length(),
                    task.schema_->get_normalized_expr().ptr()))) {
    LOG_WARN("failed to append AI expression", K(ret), KPC(task.schema_));
  } else if (OB_SUCC(ret)
             && OB_FAIL(append_ai_qualified_table(
                    sql, database_schema.get_database_name_str(),
                    base_schema.get_table_name_str()))) {
    LOG_WARN("failed to append AI base table", K(ret));
  } else if (OB_SUCC(ret)
             && OB_FAIL(sql.append_fmt(" WHERE %.*s AND ",
                                      rowkey_predicate.length(),
                                      rowkey_predicate.ptr()))) {
    LOG_WARN("failed to append AI evaluation rowkey", K(ret));
  } else if (OB_SUCC(ret)
             && OB_FAIL(append_ai_identifier(
                    sql, request_column->get_column_name_str()))) {
    LOG_WARN("failed to append AI request guard", K(ret));
  } else if (OB_SUCC(ret)
             && OB_FAIL(sql.append_fmt(" = X'%.*s' AND ",
                                      request_hex.length(),
                                      request_hex.ptr()))) {
    LOG_WARN("failed to append AI request value", K(ret));
  } else if (OB_SUCC(ret)
             && OB_FAIL(append_ai_identifier(
                    sql, spec_column->get_column_name_str()))) {
    LOG_WARN("failed to append AI spec guard", K(ret));
  } else if (OB_SUCC(ret)
             && OB_FAIL(sql.append_fmt(" = %ld AND ",
                                      task.schema_->get_spec_version()))) {
    LOG_WARN("failed to append AI spec value", K(ret));
  } else if (OB_SUCC(ret)
             && OB_FAIL(append_ai_identifier(
                    sql, state_column->get_column_name_str()))) {
    LOG_WARN("failed to append AI state guard", K(ret));
  } else if (OB_SUCC(ret)
             && OB_FAIL(sql.append_fmt(
                    " = %d LIMIT 1",
                    static_cast<int>(schema::AI_COLUMN_VALUE_STATE_PENDING)))) {
    LOG_WARN("failed to finish AI evaluation SQL", K(ret));
  }

  if (OB_SUCC(ret)) {
    ObISQLClient::ReadResult read_result;
    sqlclient::ObMySQLResult *result = NULL;
    sql::ObSQLSessionInfo &session = conn.get_session();
    session.set_table_name_hidden(false);
    ObAIEvalSessionGuard eval_guard(conn);
    if (OB_FAIL(eval_guard.apply(task.schema_->get_sql_mode(), task.schema_->get_time_zone()))) {
    } else if (OB_FAIL(conn.execute_read(sql.string(), read_result))) {
      LOG_WARN("failed to evaluate AI column task", K(ret),
               K(task.schema_->get_table_id()),
               K(task.schema_->get_column_id()));
    } else if (OB_ISNULL(result = read_result.get_result())) {
      ret = OB_ERR_UNEXPECTED;
      LOG_WARN("AI evaluation result is null", K(ret));
    } else if (OB_FAIL(result->next())) {
      if (OB_ITER_END == ret) {
        ret = OB_SUCCESS;
        stale = true;
      } else {
        LOG_WARN("failed to read AI evaluation result", K(ret));
      }
    } else {
      ObString result_hex;
      const int get_ret = result->get_varchar("__ai_result", result_hex);
      if (OB_ERR_NULL_VALUE == get_ret) {
        task.is_null_ = true;
        task.result_hex_.reset();
      } else if (OB_SUCCESS != get_ret) {
        ret = get_ret;
        LOG_WARN("failed to read AI result", K(ret));
      } else if (!is_ai_hex_value(result_hex)) {
        ret = OB_ERR_UNEXPECTED;
        LOG_WARN("AI result is not valid hex", K(ret), K(result_hex.length()));
      } else if (result_hex.length() > AI_WORKER_MAX_RESULT_HEX_BYTES
                 || total_result_hex_bytes
                        > AI_WORKER_MAX_RESULT_HEX_BYTES
                              - result_hex.length()) {
        ret = OB_SIZE_OVERFLOW;
        LOG_WARN("AI row result exceeds bounded worker memory", K(ret),
                 K(result_hex.length()), K(total_result_hex_bytes),
                 K(AI_WORKER_MAX_RESULT_HEX_BYTES));
      } else if (OB_FAIL(ob_write_string(
                     allocator, result_hex, task.result_hex_))) {
        LOG_WARN("failed to copy AI result", K(ret), K(result_hex.length()));
      } else {
        task.is_null_ = false;
        total_result_hex_bytes += result_hex.length();
      }
    }
  }
  return ret;
}

int evaluate_ai_tasks_batch(observer::ObInnerSQLConnection &conn,
                            ObIAllocator &allocator,
                            const schema::ObDatabaseSchema &database_schema,
                            const schema::ObTableSchema &base_schema,
                            const schema::ObAIColumnSchema &col_schema,
                            ObAIWorkerTaskGroupList &groups,
                            const ObIArray<ObAIWorkerTaskRef> &refs,
                            int64_t &total_result_hex_bytes)
{
  int ret = OB_SUCCESS;
  const schema::ObColumnSchemaV2 *request_column =
      base_schema.get_column_schema(col_schema.get_request_column_id());
  const schema::ObColumnSchemaV2 *spec_column =
      base_schema.get_column_schema(col_schema.get_result_spec_column_id());
  const schema::ObColumnSchemaV2 *state_column =
      base_schema.get_column_schema(col_schema.get_state_column_id());
  ObSqlString sql;
  if (refs.empty()) {
    return OB_SUCCESS;
  } else if (OB_ISNULL(request_column) || OB_ISNULL(spec_column) || OB_ISNULL(state_column)
             || col_schema.get_normalized_expr().empty()) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(sql.append("SELECT HEX("))) {
  } else if (OB_FAIL(append_ai_identifier(sql, request_column->get_column_name_str()))) {
  } else if (OB_FAIL(sql.append_fmt(") AS __ai_req, HEX((%.*s)) AS __ai_result FROM ",
                                    col_schema.get_normalized_expr().length(),
                                    col_schema.get_normalized_expr().ptr()))) {
  } else if (OB_FAIL(append_ai_qualified_table(sql, database_schema.get_database_name_str(),
                                               base_schema.get_table_name_str()))) {
  } else if (OB_FAIL(sql.append(" WHERE ("))) {
  }
  for (int64_t i = 0; OB_SUCC(ret) && i < refs.count(); ++i) {
    const ObAIWorkerTaskGroup &grp = *groups.at(refs.at(i).group_idx_);
    if (i > 0 && OB_FAIL(sql.append(" OR "))) {
    } else if (OB_FAIL(sql.append_fmt("((%.*s) AND ",
                                      grp.rowkey_predicate_.length(),
                                      grp.rowkey_predicate_.ptr()))) {
    } else if (OB_FAIL(append_ai_identifier(sql, request_column->get_column_name_str()))) {
    } else if (OB_FAIL(sql.append_fmt(" = X'%.*s')",
                                      grp.request_hex_.length(),
                                      grp.request_hex_.ptr()))) {
    } else if (sql.length() > AI_WORKER_BATCH_SQL_MAX_BYTES) {
      ret = OB_SIZE_OVERFLOW;
    }
  }
  if (OB_SUCC(ret)) {
    if (OB_FAIL(sql.append(") AND "))) {
    } else if (OB_FAIL(append_ai_identifier(sql, spec_column->get_column_name_str()))) {
    } else if (OB_FAIL(sql.append_fmt(" = %ld AND ", col_schema.get_spec_version()))) {
    } else if (OB_FAIL(append_ai_identifier(sql, state_column->get_column_name_str()))) {
    } else if (OB_FAIL(sql.append_fmt(" = %d",
                                      static_cast<int>(schema::AI_COLUMN_VALUE_STATE_PENDING)))) {
    }
  }

  ObSEArray<bool, 64> matched;
  ObSEArray<bool, 64> out_is_null;
  ObSEArray<ObString, 64> out_hex;
  int64_t batch_hex_bytes = 0;
  if (OB_SUCC(ret)) {
    for (int64_t i = 0; OB_SUCC(ret) && i < refs.count(); ++i) {
      if (OB_FAIL(matched.push_back(false))) {
      } else if (OB_FAIL(out_is_null.push_back(false))) {
      } else if (OB_FAIL(out_hex.push_back(ObString()))) {
      }
    }
  }

  if (OB_SUCC(ret)) {
    ObISQLClient::ReadResult read_result;
    sqlclient::ObMySQLResult *result = NULL;
    sql::ObSQLSessionInfo &session = conn.get_session();
    session.set_table_name_hidden(false);
    ObAIEvalSessionGuard eval_guard(conn);
    if (OB_FAIL(eval_guard.apply(col_schema.get_sql_mode(), col_schema.get_time_zone()))) {
    } else if (OB_FAIL(conn.execute_read(sql.string(), read_result))) {
    } else if (OB_ISNULL(result = read_result.get_result())) {
      ret = OB_ERR_UNEXPECTED;
    } else {
      int next_ret = OB_SUCCESS;
      while (OB_SUCC(ret) && OB_SUCCESS == (next_ret = result->next())) {
        ObString row_req;
        ObString result_hex;
        bool is_null = false;
        if (OB_FAIL(result->get_varchar("__ai_req", row_req))) {
        } else {
          const int get_ret = result->get_varchar("__ai_result", result_hex);
          if (OB_ERR_NULL_VALUE == get_ret) {
            is_null = true;
          } else if (OB_SUCCESS != get_ret) {
            ret = get_ret;
          } else if (!is_ai_hex_value(result_hex)) {
            ret = OB_ERR_UNEXPECTED;
          } else if (result_hex.length() > AI_WORKER_MAX_RESULT_HEX_BYTES
                     || total_result_hex_bytes + batch_hex_bytes
                            > AI_WORKER_MAX_RESULT_HEX_BYTES - result_hex.length()) {
            ret = OB_SIZE_OVERFLOW;
          }
        }
        if (OB_SUCC(ret)) {
          for (int64_t i = 0; OB_SUCC(ret) && i < refs.count(); ++i) {
            const ObAIWorkerTaskGroup &grp = *groups.at(refs.at(i).group_idx_);
            if (0 == grp.request_hex_.case_compare(row_req)) {
              matched.at(i) = true;
              out_is_null.at(i) = is_null;
              if (!is_null) {
                if (OB_FAIL(ob_write_string(allocator, result_hex, out_hex.at(i)))) {
                } else {
                  batch_hex_bytes += result_hex.length();
                }
              }
              break;
            }
          }
        }
      }
      if (OB_SUCC(ret) && OB_ITER_END != next_ret) {
        ret = next_ret;
      }
    }
  }

  if (OB_SUCC(ret)) {
    total_result_hex_bytes += batch_hex_bytes;
    for (int64_t i = 0; i < refs.count(); ++i) {
      ObAIWorkerTaskResult &task =
          groups.at(refs.at(i).group_idx_)->tasks_.at(refs.at(i).task_idx_);
      if (!matched.at(i)) {
        task.stale_ = true;
        task.eval_ret_ = OB_SUCCESS;
      } else {
        task.stale_ = false;
        task.is_null_ = out_is_null.at(i);
        task.result_hex_ = out_hex.at(i);
        task.eval_ret_ = OB_SUCCESS;
      }
    }
  }
  return ret;
}

int change_ai_task_group_state(observer::ObInnerSQLConnection &conn,
                               const uint64_t table_id,
                               const ObString &request_hex,
                               const char *lease_hex,
                               const int error_code,
                               const int64_t retry_count,
                               const bool remove_tasks)
{
  int ret = OB_SUCCESS;
  int work_ret = OB_SUCCESS;
  int64_t affected_rows = 0;
  ObSqlString sql;
  if (remove_tasks) {
    if (OB_FAIL(sql.append("DELETE FROM "))) {
      LOG_WARN("failed to start stale AI task delete", K(ret));
    } else if (OB_FAIL(append_ai_task_table(sql))) {
      LOG_WARN("failed to append centralized stale AI task table", K(ret));
    } else if (OB_FAIL(sql.append(" WHERE "))) {
      LOG_WARN("failed to append stale AI task WHERE", K(ret));
    } else if (OB_FAIL(append_ai_task_group_predicate(
                   sql, table_id, request_hex))) {
      LOG_WARN("failed to append stale AI task key", K(ret));
    } else if (OB_FAIL(sql.append_fmt(" AND `%s` = X'%s'",
                                     AI_TASK_LEASE_TOKEN, lease_hex))) {
      LOG_WARN("failed to append stale AI task lease", K(ret));
    }
  } else {
    const int64_t shift = std::min<int64_t>(retry_count, 6);
    const int64_t delay_seconds = std::min<int64_t>(1LL << shift, 60);
    if (OB_FAIL(sql.append("UPDATE "))) {
      LOG_WARN("failed to start AI task retry", K(ret));
    } else if (OB_FAIL(append_ai_task_table(sql))) {
      LOG_WARN("failed to append centralized AI retry task table", K(ret));
    } else if (OB_FAIL(sql.append_fmt(
                   " SET `%s` = %d, `%s` = `%s` + 1,"
                   " `%s` = DATE_ADD(NOW(6), INTERVAL %ld SECOND),"
                   " `%s` = NULL, `%s` = %d,"
                   " `%s` = 'AI expression evaluation failed',"
                   " `%s` = NOW(6) WHERE ",
                   AI_TASK_STATE,
                   static_cast<int>(schema::AI_COLUMN_TASK_STATE_RETRY),
                   AI_TASK_RETRY_COUNT, AI_TASK_RETRY_COUNT,
                   AI_TASK_ELIGIBLE_TS, delay_seconds,
                   AI_TASK_LEASE_TOKEN, AI_TASK_LAST_ERROR_CODE, error_code,
                   AI_TASK_LAST_ERROR_MESSAGE, AI_TASK_GMT_MODIFIED))) {
      LOG_WARN("failed to append AI task retry values", K(ret));
    } else if (OB_FAIL(append_ai_task_group_predicate(
                   sql, table_id, request_hex))) {
      LOG_WARN("failed to append AI retry task key", K(ret));
    } else if (OB_FAIL(sql.append_fmt(" AND `%s` = X'%s'",
                                     AI_TASK_LEASE_TOKEN, lease_hex))) {
      LOG_WARN("failed to append AI retry task lease", K(ret));
    }
  }
  if (OB_SUCC(ret) && OB_FAIL(conn.start_transaction())) {
    LOG_WARN("failed to start AI task state transaction", K(ret),
             K(remove_tasks));
  } else if (OB_SUCC(ret)) {
    conn.get_session().set_table_name_hidden(false);
    if (OB_FAIL(conn.execute_write(sql.string(), affected_rows))) {
      LOG_WARN("failed to change AI task group state", K(ret), K(sql),
               K(remove_tasks));
    }
    work_ret = ret;
    ret = finish_ai_worker_transaction(conn, work_ret);
  }
  return ret;
}

int append_ai_writeback_guard(ObSqlString &sql, const schema::ObTableSchema &base_schema,
                              const schema::ObAIColumnSchema &ai_schema, const ObString &request_hex)
{
  int ret = OB_SUCCESS;
  const auto *request_column = base_schema.get_column_schema(ai_schema.get_request_column_id());
  const auto *spec_column = base_schema.get_column_schema(ai_schema.get_result_spec_column_id());
  const auto *state_column = base_schema.get_column_schema(ai_schema.get_state_column_id());
  if (OB_ISNULL(request_column) || OB_ISNULL(spec_column)
      || OB_ISNULL(state_column)) {
    ret = OB_ERR_UNEXPECTED;
    LOG_WARN("AI writeback guard metadata is missing", K(ret), K(ai_schema.get_column_id()));
  } else if (OB_FAIL(append_ai_identifier(
                 sql, request_column->get_column_name_str()))) {
    LOG_WARN("failed to append AI writeback request guard", K(ret));
  } else if (OB_FAIL(sql.append_fmt(
                 " = X'%.*s' AND ", request_hex.length(),
                 request_hex.ptr()))) {
    LOG_WARN("failed to append AI writeback request id", K(ret));
  } else if (OB_FAIL(append_ai_identifier(
                 sql, spec_column->get_column_name_str()))) {
    LOG_WARN("failed to append AI writeback spec guard", K(ret));
  } else if (OB_FAIL(sql.append_fmt(
                 " = %ld AND ", ai_schema.get_spec_version()))) {
    LOG_WARN("failed to append AI writeback spec version", K(ret));
  } else if (OB_FAIL(append_ai_identifier(
                 sql, state_column->get_column_name_str()))) {
    LOG_WARN("failed to append AI writeback state guard", K(ret));
  } else if (OB_FAIL(sql.append_fmt(
                 " = %d",
                 static_cast<int>(schema::AI_COLUMN_VALUE_STATE_PENDING)))) {
    LOG_WARN("failed to append AI writeback pending state", K(ret));
  }
  return ret;
}

// Lock the base row and select only derivations that still belong to this
// request. This keeps a single UPDATE for triggers, constraints and indexes.
int select_current_ai_tasks(observer::ObInnerSQLConnection &conn,
                            const schema::ObDatabaseSchema &database_schema,
                            const schema::ObTableSchema &base_schema,
                            const ObString &rowkey_predicate,
                            const ObString &request_hex,
                            ObIArray<const ObAIWorkerTaskResult *> &current)
{
  int ret = OB_SUCCESS;
  ObSqlString sql;
  OZ(sql.append("SELECT "));
  for (int64_t i = 0; OB_SUCC(ret) && i < current.count(); ++i) {
    OZ(sql.append(i > 0 ? ", IFNULL(" : "IFNULL("));
    OZ(append_ai_writeback_guard(sql, base_schema, *current.at(i)->schema_, request_hex));
    OZ(sql.append(", 0)"));
  }
  if (OB_FAIL(ret)) {
  } else if (OB_FAIL(sql.append(" FROM "))) {
  } else if (OB_FAIL(append_ai_qualified_table(sql, database_schema.get_database_name_str(),
                                               base_schema.get_table_name_str()))) {
  } else if (OB_FAIL(sql.append_fmt(" WHERE %.*s FOR UPDATE", rowkey_predicate.length(), rowkey_predicate.ptr()))) {
  } else {
    ObISQLClient::ReadResult rows;
    sqlclient::ObMySQLResult *result = nullptr;
    if (OB_FAIL(conn.execute_read(sql.string(), rows))) {
    } else if (OB_ISNULL(result = rows.get_result())) {
      ret = OB_ERR_UNEXPECTED;
    } else if (OB_FAIL(result->next())) {
      if (OB_ITER_END == ret) {
        current.reset();
        ret = OB_SUCCESS;
      }
    } else {
      int64_t kept = 0;
      for (int64_t i = 0; OB_SUCC(ret) && i < current.count(); ++i) {
        int64_t matches = 0;
        if (OB_FAIL(result->get_int(i, matches))) {
        } else if (matches != 0) {
          current.at(kept++) = current.at(i);
        }
      }
      while (current.count() > kept) {
        current.pop_back();
      }
    }
  }
  return ret;
}

int update_ai_results(observer::ObInnerSQLConnection &conn,
                      const schema::ObDatabaseSchema &database_schema,
                      const schema::ObTableSchema &base_schema,
                      const ObString &rowkey_predicate,
                      const ObIArray<const ObAIWorkerTaskResult *> &tasks)
{
  int ret = OB_SUCCESS;
  int64_t base_affected_rows = 0;
  ObSqlString update_sql;
  if (tasks.empty()) {
    ret = OB_INVALID_ARGUMENT;
  } else if (OB_FAIL(update_sql.append("UPDATE "))) {
    LOG_WARN("failed to start AI writeback SQL", K(ret));
  } else if (OB_FAIL(append_ai_qualified_table(
                 update_sql, database_schema.get_database_name_str(),
                 base_schema.get_table_name_str()))) {
    LOG_WARN("failed to append AI writeback base table", K(ret));
  } else if (OB_FAIL(update_sql.append(" SET "))) {
    LOG_WARN("failed to append AI writeback SET", K(ret));
  }
  for (int64_t i = 0; OB_SUCC(ret) && i < tasks.count(); ++i) {
    const ObAIWorkerTaskResult &task = *tasks.at(i);
    const schema::ObColumnSchemaV2 *result_column = OB_ISNULL(task.schema_)
        ? NULL : base_schema.get_column_schema(task.schema_->get_column_id());
    const schema::ObColumnSchemaV2 *state_column = OB_ISNULL(task.schema_)
        ? NULL : base_schema.get_column_schema(task.schema_->get_state_column_id());
    if (OB_ISNULL(result_column) || OB_ISNULL(state_column)) {
      ret = OB_ERR_UNEXPECTED;
      LOG_WARN("AI writeback column metadata is missing", K(ret), K(i));
    } else if (i > 0 && OB_FAIL(update_sql.append(", "))) {
      LOG_WARN("failed to append AI writeback delimiter", K(ret));
    } else if (OB_FAIL(append_ai_identifier(
                   update_sql, result_column->get_column_name_str()))) {
      LOG_WARN("failed to append AI result column", K(ret));
    } else if (OB_SUCCESS == task.eval_ret_ && !task.is_null_
               && OB_FAIL(update_sql.append_fmt(
                      " = CONVERT(X'%.*s' USING utf8mb4), ",
                      task.result_hex_.length(), task.result_hex_.ptr()))) {
      LOG_WARN("failed to append AI result value", K(ret));
    } else if ((OB_SUCCESS != task.eval_ret_ || task.is_null_)
               && OB_FAIL(update_sql.append(" = NULL, "))) {
      LOG_WARN("failed to append AI null result", K(ret));
    } else if (OB_FAIL(append_ai_identifier(
                   update_sql, state_column->get_column_name_str()))) {
      LOG_WARN("failed to append AI value state column", K(ret));
    } else {
      const schema::ObAIColumnValueState value_state =
          OB_SUCCESS == task.eval_ret_ ? schema::AI_COLUMN_VALUE_STATE_READY
                                       : schema::AI_COLUMN_VALUE_STATE_FAILED;
      if (OB_FAIL(update_sql.append_fmt(
              " = %d", static_cast<int>(value_state)))) {
        LOG_WARN("failed to append AI value state", K(ret));
      }
    }
  }
  if (OB_SUCC(ret)
      && OB_FAIL(update_sql.append_fmt(" WHERE %.*s",
                                      rowkey_predicate.length(),
                                      rowkey_predicate.ptr()))) {
    LOG_WARN("failed to append AI writeback rowkey", K(ret));
  }
  if (OB_SUCC(ret) && OB_FAIL(conn.execute_write(update_sql.string(), base_affected_rows))) {
    LOG_WARN("failed to publish AI results", K(ret), K(update_sql));
  } else if (OB_SUCC(ret) && base_affected_rows != 1) {
    ret = OB_EAGAIN;
  }
  return ret;
}

// Read the persisted definitions without a table-wide FOR UPDATE lock so
// multiple AI workers can write back concurrently. Base-row spec_version and
// table-level DDL locks still order concurrent redefinition.
int load_active_ai_spec_versions(observer::ObInnerSQLConnection &conn,
                                 const uint64_t table_id,
                                 ObIArray<uint64_t> &col_ids,
                                 ObIArray<int64_t> &spec_versions)
{
  int ret = OB_SUCCESS;
  ObSqlString sql;
  ObISQLClient::ReadResult rows;
  sqlclient::ObMySQLResult *result = NULL;
  col_ids.reset();
  spec_versions.reset();
  if (OB_FAIL(sql.assign_fmt(
          "SELECT column_id, spec_version FROM oceanbase.%s WHERE table_id = %lu",
          OB_ALL_AI_COLUMN_TNAME,
          schema::ObSchemaUtils::get_extract_schema_id(table_id)))) {
  } else {
    conn.get_session().set_table_name_hidden(false);
    if (OB_FAIL(conn.execute_read(sql.string(), rows))) {
    } else if (OB_ISNULL(result = rows.get_result())) {
      ret = OB_ERR_UNEXPECTED;
    } else {
      int next_ret = OB_SUCCESS;
      while (OB_SUCC(ret) && OB_SUCCESS == (next_ret = result->next())) {
        int64_t col_id = 0;
        int64_t spec_ver = 0;
        if (OB_FAIL(result->get_int("column_id", col_id))) {
        } else if (OB_FAIL(result->get_int("spec_version", spec_ver))) {
        } else if (OB_FAIL(col_ids.push_back(static_cast<uint64_t>(col_id)))) {
        } else if (OB_FAIL(spec_versions.push_back(spec_ver))) {
        }
      }
      if (OB_SUCC(ret) && OB_ITER_END != next_ret) {
        ret = next_ret;
      }
    }
  }
  return ret;
}

bool is_ai_spec_active(const ObIArray<uint64_t> &col_ids,
                       const ObIArray<int64_t> &spec_versions,
                       const schema::ObAIColumnSchema &definition)
{
  for (int64_t i = 0; i < col_ids.count(); ++i) {
    if (col_ids.at(i) == definition.get_column_id()) {
      return spec_versions.at(i) == definition.get_spec_version();
    }
  }
  return false;
}

int writeback_ai_task_group_in_tx(observer::ObInnerSQLConnection &conn,
                                  const schema::ObDatabaseSchema &database_schema,
                                  const schema::ObTableSchema &base_schema,
                                  const uint64_t table_id,
                                  const ObString &rowkey_predicate,
                                  const ObString &request_hex,
                                  const char *lease_hex,
                                  const ObIArray<ObAIWorkerTaskResult> &tasks,
                                  bool &specs_verified,
                                  ObIArray<uint64_t> &active_col_ids,
                                  ObIArray<int64_t> &active_spec_versions)
{
  int ret = OB_SUCCESS;
  ObSEArray<const ObAIWorkerTaskResult *, 4> current;
  for (int64_t i = 0; OB_SUCC(ret) && i < tasks.count(); ++i) {
    const ObAIWorkerTaskResult &task = tasks.at(i);
    if (!task.stale_ && OB_NOT_NULL(task.schema_) && OB_FAIL(current.push_back(&task))) {
    }
  }
  conn.get_session().set_table_name_hidden(false);
  if (OB_SUCC(ret) && !current.empty()
      && OB_FAIL(select_current_ai_tasks(conn, database_schema, base_schema, rowkey_predicate,
                                         request_hex, current))) {
    LOG_WARN("failed to verify AI request on the base row", K(ret), K(table_id));
  }
  // Verify active spec_versions AFTER select_current_ai_tasks acquires the base
  // table ROW_EXCLUSIVE lock so concurrent ALTER TABLE MODIFY AI COLUMN cannot
  // commit a newer spec_version between validation and update_ai_results.
  if (OB_SUCC(ret) && !current.empty()) {
    if (!specs_verified) {
      if (OB_FAIL(load_active_ai_spec_versions(conn, table_id, active_col_ids, active_spec_versions))) {
        LOG_WARN("failed to load active AI column spec versions", K(ret), K(table_id));
      } else {
        specs_verified = true;
      }
    }
    if (OB_SUCC(ret)) {
      ObSEArray<const ObAIWorkerTaskResult *, 4> active_current;
      for (int64_t i = 0; OB_SUCC(ret) && i < current.count(); ++i) {
        const ObAIWorkerTaskResult *task = current.at(i);
        if (OB_NOT_NULL(task) && OB_NOT_NULL(task->schema_)
            && is_ai_spec_active(active_col_ids, active_spec_versions, *task->schema_)) {
          if (OB_FAIL(active_current.push_back(task))) {
          }
        }
      }
      if (OB_SUCC(ret) && OB_FAIL(current.assign(active_current))) {
      }
    }
  }
  if (OB_SUCC(ret) && !current.empty()
      && OB_FAIL(update_ai_results(conn, database_schema, base_schema, rowkey_predicate, current))) {
  }
  if (OB_SUCC(ret) && !tasks.empty()) {
    if (current.count() == tasks.count()) {
      int64_t deleted = 0;
      ObSqlString cleanup;
      if (OB_FAIL(cleanup.append("DELETE FROM "))) {
      } else if (OB_FAIL(append_ai_task_table(cleanup))) {
      } else if (OB_FAIL(cleanup.append(" WHERE "))) {
      } else if (OB_FAIL(append_ai_task_group_predicate(cleanup, table_id, request_hex))) {
      } else if (OB_FAIL(cleanup.append_fmt(" AND lease_token = X'%s' AND column_id IN (", lease_hex))) {
      }
      for (int64_t i = 0; OB_SUCC(ret) && i < tasks.count(); ++i) {
        if (OB_FAIL(cleanup.append_fmt(0 == i ? "%lu" : ", %lu", tasks.at(i).column_id_))) {
        }
      }
      if (OB_SUCC(ret) && OB_FAIL(cleanup.append(")"))) {
      } else if (OB_SUCC(ret) && OB_FAIL(conn.execute_write(cleanup.string(), deleted))) {
        LOG_WARN("failed to remove leased AI task group", K(ret), K(tasks.count()));
      } else if (OB_SUCC(ret) && deleted != tasks.count()) {
        ret = OB_EAGAIN;
      }
    } else {
      int64_t published_idx = 0;
      for (int64_t i = 0; OB_SUCC(ret) && i < tasks.count(); ++i) {
        const ObAIWorkerTaskResult &task = tasks.at(i);
        const bool published = published_idx < current.count() && current.at(published_idx) == &task;
        int64_t deleted = 0;
        ObSqlString cleanup;
        if (OB_FAIL(cleanup.append("DELETE FROM "))) {
        } else if (OB_FAIL(append_ai_task_table(cleanup))) {
        } else if (OB_FAIL(cleanup.append(" WHERE "))) {
        } else if (OB_FAIL(append_ai_task_group_predicate(cleanup, table_id, request_hex))) {
        } else if (OB_FAIL(cleanup.append_fmt(" AND column_id = %lu AND lease_token = X'%s'",
                                              task.column_id_, lease_hex))) {
        } else if (OB_FAIL(conn.execute_write(cleanup.string(), deleted))) {
          LOG_WARN("failed to remove leased AI task", K(ret), K(task.column_id_));
        } else if (published) {
          ++published_idx;
          if (deleted != 1) {
            ret = OB_EAGAIN;
          }
        }
      }
    }
  }
  return ret;
}

int writeback_ai_task_group(observer::ObInnerSQLConnection &conn,
                            const schema::ObDatabaseSchema &database_schema,
                            const schema::ObTableSchema &base_schema,
                            const uint64_t table_id,
                            const ObString &rowkey_predicate,
                            const ObString &request_hex,
                            const char *lease_hex,
                            const ObIArray<ObAIWorkerTaskResult> &tasks,
                            bool *rollback_failed = NULL)
{
  int ret = OB_SUCCESS;
  if (OB_FAIL(conn.start_transaction())) {
    LOG_WARN("failed to start AI writeback transaction", K(ret));
  } else {
    bool specs_verified = false;
    ObSEArray<uint64_t, 8> active_col_ids;
    ObSEArray<int64_t, 8> active_spec_versions;
    ret = writeback_ai_task_group_in_tx(conn, database_schema, base_schema, table_id,
                                        rowkey_predicate, request_hex, lease_hex, tasks,
                                        specs_verified, active_col_ids, active_spec_versions);
    ret = finish_ai_worker_transaction(conn, ret, rollback_failed);
  }
  return ret;
}

int writeback_ai_task_chunk(observer::ObInnerSQLConnection &conn,
                            const schema::ObDatabaseSchema &database_schema,
                            const schema::ObTableSchema &base_schema,
                            const uint64_t table_id,
                            const char *lease_hex,
                            const ObIArray<ObAIWorkerTaskGroup *> &chunk,
                            bool &rollback_failed)
{
  int ret = OB_SUCCESS;
  rollback_failed = false;
  if (chunk.empty()) {
    return OB_SUCCESS;
  } else if (OB_FAIL(conn.start_transaction())) {
    LOG_WARN("failed to start AI chunk writeback transaction", K(ret));
  } else {
    ObSEArray<ObAIWorkerTaskGroup *, 16> ordered_chunk;
    if (OB_FAIL(ordered_chunk.assign(chunk))) {
    } else if (ordered_chunk.count() > 1) {
      lib::ob_sort(ordered_chunk.begin(), ordered_chunk.end(),
                   [](const ObAIWorkerTaskGroup *lhs, const ObAIWorkerTaskGroup *rhs) {
                     return lhs->rowkey_predicate_.compare(rhs->rowkey_predicate_) < 0;
                   });
    }
    bool specs_verified = false;
    ObSEArray<uint64_t, 8> active_col_ids;
    ObSEArray<int64_t, 8> active_spec_versions;
    for (int64_t i = 0; OB_SUCC(ret) && i < ordered_chunk.count(); ++i) {
      const ObAIWorkerTaskGroup &grp = *ordered_chunk.at(i);
      ret = writeback_ai_task_group_in_tx(conn, database_schema, base_schema, table_id,
                                          grp.rowkey_predicate_, grp.request_hex_,
                                          lease_hex, grp.tasks_,
                                          specs_verified, active_col_ids, active_spec_versions);
    }
    ret = finish_ai_worker_transaction(conn, ret, &rollback_failed);
  }
  return ret;
}

int writeback_single_group_with_retry(observer::ObInnerSQLConnection &conn,
                                      const schema::ObDatabaseSchema &database_schema,
                                      const schema::ObTableSchema &base_schema,
                                      const uint64_t table_id,
                                      const char *lease_hex,
                                      ObAIWorkerTaskGroup &grp,
                                      bool &conn_dirty)
{
  int ret = OB_SUCCESS;
  int writeback_ret = OB_SUCCESS;
  bool rollback_failed = false;
  conn_dirty = false;
  for (int64_t attempt = 0; attempt <= AI_WORKER_LOCAL_CONFLICT_RETRIES; ++attempt) {
    writeback_ret = writeback_ai_task_group(
        conn, database_schema, base_schema, table_id,
        grp.rowkey_predicate_, grp.request_hex_, lease_hex, grp.tasks_, &rollback_failed);
    if (rollback_failed || conn.get_session().get_in_transaction()
        || OB_SUCCESS == writeback_ret || OB_EAGAIN == writeback_ret
        || !is_transient_writeback_conflict(writeback_ret)) {
      break;
    }
    if (attempt < AI_WORKER_LOCAL_CONFLICT_RETRIES) {
      const int64_t backoff_ms = 5 + attempt * 5 + (rand() % 5);
      ob_usleep(backoff_ms * 1000);
    }
  }
  if (rollback_failed || conn.get_session().get_in_transaction()) {
    conn_dirty = true;
    ret = OB_SUCCESS != writeback_ret ? writeback_ret : OB_ERR_UNEXPECTED;
  } else if (OB_SUCCESS == writeback_ret) {
  } else if (OB_EAGAIN == writeback_ret) {
    LOG_DEBUG("AI task group lease changed during writeback", K(writeback_ret), K(table_id));
  } else if (is_transient_writeback_conflict(writeback_ret)) {
    // Transient DB lock/conflict: reschedule without discarding to FAILED state.
    if (OB_FAIL(change_ai_task_group_state(
            conn, table_id, grp.request_hex_, lease_hex,
            writeback_ret, 0, false))) {
      LOG_WARN("failed to reschedule conflicted AI writeback", K(ret), K(writeback_ret));
    }
  } else {
    bool retry_writeback = false;
    int64_t max_retry_count = 0;
    for (int64_t i = 0; i < grp.tasks_.count(); ++i) {
      max_retry_count = std::max(max_retry_count, grp.tasks_.at(i).retry_count_);
      retry_writeback = retry_writeback || (!grp.tasks_.at(i).stale_
          && OB_NOT_NULL(grp.tasks_.at(i).schema_)
          && grp.tasks_.at(i).retry_count_ < grp.tasks_.at(i).schema_->get_max_retries());
    }
    if (retry_writeback) {
      if (OB_FAIL(change_ai_task_group_state(
              conn, table_id, grp.request_hex_, lease_hex,
              writeback_ret, max_retry_count, false))) {
        LOG_WARN("failed to reschedule AI writeback", K(ret), K(writeback_ret));
      }
    } else {
      for (int64_t i = 0; i < grp.tasks_.count(); ++i) {
        grp.tasks_.at(i).eval_ret_ = writeback_ret;
        grp.tasks_.at(i).is_null_ = true;
        grp.tasks_.at(i).result_hex_.reset();
      }
      const int fail_wb_ret = writeback_ai_task_group(
          conn, database_schema, base_schema, table_id,
          grp.rowkey_predicate_, grp.request_hex_, lease_hex, grp.tasks_, &rollback_failed);
      if (rollback_failed || conn.get_session().get_in_transaction()) {
        conn_dirty = true;
        ret = OB_SUCCESS != fail_wb_ret ? fail_wb_ret : OB_ERR_UNEXPECTED;
        LOG_WARN("failed to rollback while persisting terminal AI writeback failure",
                 K(ret), K(writeback_ret));
      } else if (OB_EAGAIN == fail_wb_ret) {
        LOG_DEBUG("AI task group lease changed while persisting terminal failure",
                  K(fail_wb_ret), K(table_id));
      } else if (OB_SUCCESS != fail_wb_ret) {
        ret = fail_wb_ret;
        LOG_WARN("failed to persist terminal AI writeback failure", K(ret), K(writeback_ret));
      }
    }
  }
  return ret;
}

int process_ai_task_batch(observer::ObInnerSQLConnection &conn,
                          lib::ObMutex &claim_mutex,
                          ObAiService *service,
                          bool &did_work,
                          int64_t &next_wait_us)
{
  int ret = OB_SUCCESS;
  schema::ObSchemaGetterGuard schema_guard;
  ObArenaAllocator allocator("AIColumnWorker");
  const schema::ObTableSchema *base_schema = NULL;
  const schema::ObDatabaseSchema *database_schema = NULL;
  uint64_t table_id = OB_INVALID_ID;
  ObSEArray<ObString, 64> claimed_requests;
  ObAIWorkerTaskGroupList groups;
  bool claimed = false;
  bool stale = false;
  char lease_hex[33] = {'\0'};
  did_work = false;
  next_wait_us = AI_WORKER_RECOVERY_SCAN_US;

  // Use non-blocking trylock on claim_mutex so peer AI workers never pile up
  // blocking or deadlock across multi-column request_id groups; if another
  // worker is currently claiming, yield 1ms (or wake immediately via chain-wakeup).
  if (OB_SUCCESS != claim_mutex.trylock()) {
    next_wait_us = 1000;
    return OB_SUCCESS;
  }
  if (OB_FAIL(claim_ai_task_batch(conn, allocator, table_id, claimed_requests,
                                  lease_hex, claimed, next_wait_us))) {
    LOG_WARN("failed to claim AI task batch", K(ret));
  }
  (void)claim_mutex.unlock();

  if (OB_FAIL(ret) || !claimed) {
    return ret;
  }

  // Bypass ObPlanCache for all dynamic hex-literal / variable-IN-list / writeback
  // SQL in this batch so AI background workers never write-lock plan-cache buckets
  // or evict foreground query plans.
  ScopedPlanCacheBypass pc_bypass(conn.get_session());

  if (OB_NOT_NULL(service) && claimed_requests.count() >= 4) {
    // Chain-wake one peer worker when backlog exceeds a tiny single-row write.
    service->wakeup();
  }

  did_work = true;
  if (OB_FAIL(GCTX.schema_service_->get_runtime_schema_guard(schema_guard))) {
    LOG_WARN("failed to get schema for AI task batch", K(ret));
  } else if (OB_FAIL(schema_guard.get_table_schema(table_id, base_schema))) {
    LOG_WARN("failed to load AI task base table", K(ret), K(table_id));
  } else if (OB_ISNULL(base_schema)) {
    if (OB_FAIL(GCTX.schema_service_->get_runtime_schema_guard_with_version_in_inner_table(schema_guard))) {
      LOG_WARN("failed to refresh schema for AI task batch", K(ret));
    } else if (OB_FAIL(schema_guard.get_table_schema(table_id, base_schema))) {
      LOG_WARN("failed to load AI task base table after refresh", K(ret), K(table_id));
    }
  }
  if (OB_FAIL(ret)) {
  } else if (OB_ISNULL(base_schema)
             || !base_schema->is_user_table()
             || base_schema->is_index_table()
             || base_schema->get_ai_column_schema_count() <= 0) {
    stale = true;
  } else if (OB_FAIL(schema_guard.get_database_schema(
                 base_schema->get_database_id(), database_schema))) {
    LOG_WARN("failed to load AI task database", K(ret), K(table_id));
  } else if (OB_ISNULL(database_schema)) {
    stale = true;
  } else if (OB_FAIL(conn.get_session().set_default_database(
                 database_schema->get_database_name_str()))) {
    LOG_WARN("failed to set AI worker database", K(ret), K(table_id));
  }

  if (OB_SUCC(ret) && stale) {
    if (OB_FAIL(delete_claimed_ai_task_batch(conn, table_id, claimed_requests, lease_hex))) {
      LOG_WARN("failed to remove stale AI task batch", K(ret), K(table_id));
    }
    return ret;
  }

  if (OB_SUCC(ret)
      && OB_FAIL(fetch_claimed_ai_task_groups(conn, allocator, *base_schema, table_id,
                                              claimed_requests, lease_hex, groups))) {
    LOG_WARN("failed to fetch claimed AI task groups", K(ret), K(table_id));
  } else if (OB_SUCC(ret) && groups.empty()) {
    return ret;
  }

  // Group non-stale tasks by column_id so each column evaluates all claimed rows
  // in one vectorized SQL query (invoking ObExprAIEmbed::eval_ai_embed_batch).
  if (OB_SUCC(ret)) {
    ObSEArray<uint64_t, 8> distinct_cols;
    for (int64_t g = 0; OB_SUCC(ret) && g < groups.count(); ++g) {
      const ObAIWorkerTaskGroup &grp = *groups.at(g);
      for (int64_t t = 0; OB_SUCC(ret) && t < grp.tasks_.count(); ++t) {
        const ObAIWorkerTaskResult &task = grp.tasks_.at(t);
        if (task.stale_ || OB_ISNULL(task.schema_)) {
          continue;
        }
        bool seen = false;
        for (int64_t c = 0; c < distinct_cols.count(); ++c) {
          if (distinct_cols.at(c) == task.column_id_) {
            seen = true;
            break;
          }
        }
        if (!seen && OB_FAIL(distinct_cols.push_back(task.column_id_))) {
        }
      }
    }

    int64_t total_result_hex_bytes = 0;
    for (int64_t c = 0; OB_SUCC(ret) && c < distinct_cols.count(); ++c) {
      const uint64_t col_id = distinct_cols.at(c);
      const schema::ObAIColumnSchema *col_schema = base_schema->get_ai_column_schema(col_id);
      ObSEArray<ObAIWorkerTaskRef, 64> refs;
      for (int64_t g = 0; OB_SUCC(ret) && g < groups.count(); ++g) {
        const ObAIWorkerTaskGroup &grp = *groups.at(g);
        for (int64_t t = 0; OB_SUCC(ret) && t < grp.tasks_.count(); ++t) {
          const ObAIWorkerTaskResult &task = grp.tasks_.at(t);
          if (!task.stale_ && OB_NOT_NULL(task.schema_) && task.column_id_ == col_id) {
            if (OB_FAIL(refs.push_back(ObAIWorkerTaskRef(g, t)))) {
            }
          }
        }
      }
      if (OB_FAIL(ret) || refs.empty() || OB_ISNULL(col_schema)) {
        continue;
      }
      bool batch_evaluated = false;
      if (refs.count() > 1) {
        const int batch_ret = evaluate_ai_tasks_batch(
            conn, allocator, *database_schema, *base_schema, *col_schema,
            groups, refs, total_result_hex_bytes);
        if (OB_SUCCESS == batch_ret) {
          batch_evaluated = true;
        } else {
          LOG_WARN("batched AI task evaluation failed; falling back to per-row evaluation",
                   K(batch_ret), K(table_id), K(col_id), "batch_rows", refs.count());
        }
      }
      if (!batch_evaluated) {
        for (int64_t r = 0; r < refs.count(); ++r) {
          ObAIWorkerTaskGroup &grp = *groups.at(refs.at(r).group_idx_);
          ObAIWorkerTaskResult &task = grp.tasks_.at(refs.at(r).task_idx_);
          const int eval_ret = evaluate_ai_task(
              conn, allocator, *database_schema, *base_schema,
              grp.rowkey_predicate_, grp.request_hex_,
              total_result_hex_bytes, task, task.stale_);
          task.eval_ret_ = eval_ret;
          if (OB_SUCCESS != eval_ret) {
            LOG_WARN("AI task evaluation failed", K(eval_ret),
                     K(task.schema_->get_table_id()),
                     K(task.schema_->get_column_id()),
                     K(task.retry_count_));
          }
        }
      }
    }
  }

  if (OB_SUCC(ret)) {
    ObSEArray<ObAIWorkerTaskGroup *, 64> ready_groups;
    for (int64_t g = 0; OB_SUCC(ret) && g < groups.count(); ++g) {
      ObAIWorkerTaskGroup &grp = *groups.at(g);
      bool need_retry = false;
      int first_error = OB_SUCCESS;
      int64_t max_retry_count = 0;
      for (int64_t t = 0; t < grp.tasks_.count(); ++t) {
        const ObAIWorkerTaskResult &task = grp.tasks_.at(t);
        max_retry_count = std::max(max_retry_count, task.retry_count_);
        if (!task.stale_ && OB_SUCCESS != task.eval_ret_) {
          if (OB_SUCCESS == first_error) {
            first_error = task.eval_ret_;
          }
          if (OB_NOT_NULL(task.schema_) && task.retry_count_ < task.schema_->get_max_retries()) {
            need_retry = true;
          }
        }
      }
      if (need_retry) {
        const int resched_ret = change_ai_task_group_state(
            conn, table_id, grp.request_hex_, lease_hex,
            first_error, max_retry_count, false);
        if (OB_SUCCESS != resched_ret) {
          LOG_WARN("failed to reschedule AI task group", K(resched_ret), K(table_id));
          if (conn.get_session().get_in_transaction()) {
            ret = resched_ret;
            break;
          }
        }
      } else if (OB_FAIL(ready_groups.push_back(&grp))) {
      }
    }

    for (int64_t start = 0; OB_SUCC(ret) && start < ready_groups.count();
         start += AI_WORKER_WRITEBACK_CHUNK) {
      const int64_t end = std::min<int64_t>(start + AI_WORKER_WRITEBACK_CHUNK, ready_groups.count());
      const int64_t count = end - start;
      if (count > 1) {
        ObSEArray<ObAIWorkerTaskGroup *, 16> chunk;
        for (int64_t i = start; OB_SUCC(ret) && i < end; ++i) {
          if (OB_FAIL(chunk.push_back(ready_groups.at(i)))) {
          }
        }
        if (OB_SUCC(ret)) {
          bool chunk_rollback_failed = false;
          const int chunk_ret = writeback_ai_task_chunk(
              conn, *database_schema, *base_schema, table_id, lease_hex, chunk, chunk_rollback_failed);
          if (OB_SUCCESS == chunk_ret) {
            continue;
          }
          if (chunk_rollback_failed || conn.get_session().get_in_transaction()) {
            ret = chunk_ret;
            LOG_WARN("AI chunk writeback left session dirty; aborting batch",
                     K(chunk_ret), K(chunk_rollback_failed), K(table_id));
            break;
          }
          LOG_DEBUG("AI chunk writeback fell back to per-group writeback",
                    K(chunk_ret), K(table_id), K(count));
        }
      }
      for (int64_t i = start; OB_SUCC(ret) && i < end; ++i) {
        bool grp_conn_dirty = false;
        const int grp_ret = writeback_single_group_with_retry(
            conn, *database_schema, *base_schema, table_id,
            lease_hex, *ready_groups.at(i), grp_conn_dirty);
        if (OB_SUCCESS != grp_ret) {
          LOG_WARN("AI single-group writeback failed", K(grp_ret), K(grp_conn_dirty), K(table_id));
          if (grp_conn_dirty || conn.get_session().get_in_transaction()) {
            ret = grp_ret;
            break;
          }
        }
      }
    }
  }
  return ret;
}

} // namespace

ObAiService::ObAiService()
  : share::ObThreadPool(),
    is_inited_(false),
    worker_cond_(),
    wakeup_epoch_(0),
    waiting_workers_(0),
    claim_mutex_(),
    startup_reclaimed_(false)
{
}

ObAiService::~ObAiService()
{
  destroy();
}

int ObAiService::server_module_init(ObAiService* &ai_service)
{
  int ret = OB_SUCCESS;
  if (OB_ISNULL(ai_service)) {
    ret = OB_INVALID_ARGUMENT;
  } else if (OB_FAIL(ai_service->init())) {
  }
  return ret;
}

int ObAiService::init()
{
  int ret = OB_SUCCESS;
  const int64_t worker_thread_count = config::ai_column_worker_thread_count();
  if (IS_INIT) {
    ret = OB_INIT_TWICE;
    LOG_WARN("ObAiService already initialized", K(ret));
  } else if (OB_UNLIKELY(worker_thread_count < AI_WORKER_MIN_THREAD_COUNT
                         || worker_thread_count > AI_WORKER_MAX_THREAD_COUNT)) {
    ret = OB_INVALID_CONFIG;
    LOG_WARN("invalid AI column worker thread count",
             K(ret), K(worker_thread_count));
  } else if (FALSE_IT(ObThreadPool::set_run_wrapper(
                 share::server_runtime()))) {
  } else if (OB_FAIL(ObThreadPool::set_thread_count(worker_thread_count))) {
    LOG_WARN("failed to configure AI worker thread count",
             K(ret), K(worker_thread_count));
  } else if (OB_FAIL(worker_cond_.init(ObWaitEventIds::DEFAULT_COND_WAIT))) {
    LOG_WARN("failed to initialize AI worker condition", K(ret));
  } else if (OB_FAIL(ObThreadPool::init())) {
    LOG_WARN("failed to initialize AI worker thread", K(ret));
    worker_cond_.destroy();
  } else {
    is_inited_ = true;
    LOG_INFO("AI service initialized", K(worker_thread_count));
  }
  return ret;
}

int ObAiService::start()
{
  int ret = OB_SUCCESS;
  if (!is_inited_) {
    ret = OB_NOT_INIT;
    LOG_WARN("AI service is not initialized", K(ret));
  } else if (OB_FAIL(ObThreadPool::start())) {
    LOG_WARN("failed to start AI worker", K(ret));
  }
  return ret;
}

void ObAiService::stop()
{
  ObThreadPool::stop();
  wakeup_epoch_.fetch_add(1, std::memory_order_seq_cst);
  ObThreadCondGuard guard(worker_cond_);
  worker_cond_.broadcast();
}

void ObAiService::wait()
{
  ObThreadPool::wait();
}

void ObAiService::destroy()
{
  if (is_inited_) {
    stop();
    wait();
    worker_cond_.destroy();
    is_inited_ = false;
  }
}

void ObAiService::run1()
{
  sqlclient::ObISQLConnectionGuard conn_guard;
  observer::ObInnerSQLConnection *conn = NULL;
  while (!has_set_stop()) {
    const uint64_t observed_epoch = wakeup_epoch_.load(std::memory_order_seq_cst);
    bool did_work = false;
    int64_t next_wait_us = AI_WORKER_RECOVERY_SCAN_US;
    int ret = OB_SUCCESS;
    if (OB_ISNULL(conn)) {
      if (OB_FAIL(observer::ObInnerSQLConnection::create_connection_with_owned_session(
              false, 0, conn_guard))) {
        LOG_WARN("failed to create persistent AI worker SQL connection", K(ret));
      } else if (OB_ISNULL(conn = static_cast<observer::ObInnerSQLConnection *>(
                                      conn_guard.get_ptr()))) {
        ret = OB_ERR_UNEXPECTED;
      } else {
        conn->get_session().set_ai_column_internal_dml(true);
      }
    }
    if (OB_SUCC(ret)) {
      ret = process_one_round_(*conn, did_work, next_wait_us);
    }
    if (OB_SUCCESS != ret) {
      LOG_WARN("AI worker round failed", K(ret));
      conn = NULL;
      conn_guard.reset();
      if (!has_set_stop()) {
        ob_usleep(AI_WORKER_STARTUP_RETRY_US);
      }
    } else if (!did_work) {
      wait_for_work_(std::min(next_wait_us, AI_WORKER_RECOVERY_SCAN_US), observed_epoch);
    }
  }
}

void ObAiService::wakeup()
{
  // seq_cst Dekker pair with wait_for_work_(): increment epoch before checking
  // waiting_workers_ so active workers absorb notifications with zero mutex lock,
  // while sleeping workers never miss a wakeup.
  wakeup_epoch_.fetch_add(1, std::memory_order_seq_cst);
  if (waiting_workers_.load(std::memory_order_seq_cst) > 0) {
    ObThreadCondGuard guard(worker_cond_);
    worker_cond_.signal();
  }
}

void ObAiService::wait_for_work_(const int64_t wait_us, const uint64_t observed_epoch)
{
  if (wakeup_epoch_.load(std::memory_order_seq_cst) != observed_epoch || has_set_stop()) {
    return;
  }
  ObThreadCondGuard guard(worker_cond_);
  waiting_workers_.fetch_add(1, std::memory_order_seq_cst);
  if (wakeup_epoch_.load(std::memory_order_seq_cst) == observed_epoch && !has_set_stop()) {
    worker_cond_.wait_us(std::max<int64_t>(1, wait_us));
  }
  waiting_workers_.fetch_sub(1, std::memory_order_seq_cst);
}

int ObAiService::ensure_startup_reclaimed_(observer::ObInnerSQLConnection &conn)
{
  int ret = OB_SUCCESS;
  if (!startup_reclaimed_.load(std::memory_order_acquire)) {
    lib::ObMutexGuard claim_guard(claim_mutex_);
    if (!startup_reclaimed_.load(std::memory_order_acquire)) {
      conn.set_user_timeout(AI_WORKER_METADATA_QUERY_TIMEOUT_US);
      if (OB_FAIL(reclaim_orphaned_running_tasks(conn))) {
        LOG_WARN("startup AI task reclaim not ready yet", K(ret));
      } else {
        startup_reclaimed_.store(true, std::memory_order_release);
        wakeup_epoch_.fetch_add(1, std::memory_order_seq_cst);
        ObThreadCondGuard guard(worker_cond_);
        worker_cond_.broadcast();
      }
      conn.set_user_timeout(0);
    }
  }
  return ret;
}

int ObAiService::process_one_round_(observer::ObInnerSQLConnection &conn,
                                    bool &did_work,
                                    int64_t &next_wait_us)
{
  int ret = OB_SUCCESS;
  did_work = false;
  next_wait_us = AI_WORKER_RECOVERY_SCAN_US;
  if (OB_ISNULL(GCTX.schema_service_)) {
    ret = OB_NOT_INIT;
    next_wait_us = AI_WORKER_STARTUP_RETRY_US;
    LOG_WARN("schema service is null for AI worker", K(ret));
  } else if (OB_FAIL(ensure_startup_reclaimed_(conn))) {
    next_wait_us = AI_WORKER_STARTUP_RETRY_US;
  } else if (OB_FAIL(process_ai_task_batch(conn, claim_mutex_, this, did_work, next_wait_us))) {
    LOG_WARN("failed to process centralized AI task batch", K(ret));
  }
  return ret;
}

int ObAiService::get_ai_service_guard(ObAiServiceGuard &ai_service_guard)
{
  // TODO: implement after cache support
  int ret = OB_SUCCESS;
  return ret;
}

ObAiServiceGuard::ObAiServiceGuard()
  : local_allocator_(ObMemAttr("AiServiceGuard", ObCtxIds::DEFAULT_CTX_ID))
{
}

ObAiServiceGuard::~ObAiServiceGuard()
{
}

int ObAiServiceGuard::check_access_privilege()
{
  int ret = OB_SUCCESS;
  bool has_priv = false;

  sql::ObSQLSessionInfo *session = nullptr;
  if (OB_ISNULL(session = THIS_WORKER.get_session())) {
    // system background task thread do not have session, skip check
  } else {
    ObArenaAllocator tmp_allocator;
    share::schema::ObSchemaGetterGuard *schema_guard = session->get_cur_exec_ctx()->get_sql_ctx()->schema_guard_;
    if (OB_ISNULL(schema_guard)) {
      ret = OB_ERR_UNEXPECTED;
    } else {
      sql::ObAIServiceEndpointPrivUtil priv_util(*schema_guard);
      share::schema::ObSessionPrivInfo session_priv;
      uint64_t user_id = session->get_priv_user_id();
      if (user_id == OB_INVALID_ID) {
        user_id = OB_SYS_USER_ID;
      }
      if (OB_FAIL(schema_guard->get_session_priv_info(
                                                    user_id,
                                                    session->get_database_name(),
                                                    session_priv))) {
      } else if (OB_FAIL(priv_util.check_access_ai_model_priv(tmp_allocator, session_priv, has_priv))) {
      } else if (!has_priv) {
        ret = OB_ERR_NO_PRIVILEGE;
        LOG_WARN("no privilege for ai model access", K(ret));
        LOG_USER_ERROR(OB_ERR_NO_PRIVILEGE, "access ai model");
      }
    }
  }

  return ret;
}

int ObAiServiceGuard::get_ai_endpoint(const common::ObString &name, const share::ObAiModelEndpointInfo *&endpoint_info)
{
  int ret = OB_SUCCESS;
  ObAiModelEndpointInfo *tmp_endpoint_info = nullptr;

  if (OB_FAIL(check_access_privilege())) {
  } else if (OB_ISNULL(tmp_endpoint_info = OB_NEWx(ObAiModelEndpointInfo, &local_allocator_))) {
    ret = OB_ALLOCATE_MEMORY_FAILED;
  } else if (OB_FAIL(ObAiServiceExecutor::read_ai_endpoint(local_allocator_, name, *tmp_endpoint_info))) {
  } else {
    endpoint_info = tmp_endpoint_info;
  }
  return ret;
}

int ObAiServiceGuard::get_ai_endpoint_by_ai_model_name(const common::ObString &ai_model_name, const share::ObAiModelEndpointInfo *&endpoint_info, bool need_check)
{
  int ret = OB_SUCCESS;
  ObAiModelEndpointInfo *tmp_endpoint_info = nullptr;

  if (need_check && OB_FAIL(check_access_privilege())) {
    LOG_WARN("failed to check access privilege", K(ret));
  } else if (OB_ISNULL(tmp_endpoint_info = OB_NEWx(ObAiModelEndpointInfo, &local_allocator_))) {
    ret = OB_ALLOCATE_MEMORY_FAILED;
  } else if (OB_FAIL(ObAiServiceExecutor::read_ai_endpoint_by_ai_model_name(local_allocator_, ai_model_name, *tmp_endpoint_info))) {
  } else {
    endpoint_info = tmp_endpoint_info;
  }
  return ret;
}

} // namespace omt
} // namespace oceanbase
