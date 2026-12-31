/* Copyright (c) 2026, Justin Swanhart and contributors.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License, version 2.0, for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */

/**
  @file plugin/mview_rewrite/mview_rewrite_plugin.cc

  The plugin MVIEW_REWRITE answers SELECT statements from materialized views.
  See mview_rewrite.h for the algorithm. The server calls it for every SELECT
  that is parsed, and for the prepared ones when they are executed
  (include/mysql/plugin_query_rewrite.h).

  The registry: the definitions of the views are read (mview_load_all()) and
  analysed in a thread of the plugin with its own session, whenever
  mview_registry_version has changed. A statement waits for the load when
  that cannot block other sessions (it holds no metadata locks); otherwise it
  is not rewritten while the registry is out of date. A registry that is out
  of date is never used: a view could have been dropped or created again with
  another definition.

  Which views may answer a statement: a view with REFRESH SYNCHRONOUS if the
  MVIEW_REFRESH daemon keeps it current (mview_is_maintained()); it trails
  the commits of its base tables by the delay of the daemon. A view with
  REFRESH MANUAL holds the data of its last refresh: it is used only when the
  session sets mview_rewrite_use_manual_views.
*/

#include "mview_rewrite.h"
#include "mysql/plugin_query_rewrite.h"
#include "log.h"
#include "mysqld.h"
#include "sql_base.h"
#include "sql_parse.h"
#include "transaction.h"
#include "tztime.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>

using namespace mv_rewrite;

/* ------------------------------------------------------------------ */
/* Variables                                                           */
/* ------------------------------------------------------------------ */

static MYSQL_THDVAR_BOOL(enabled, PLUGIN_VAR_OPCMDARG,
  "Answer SELECT statements from materialized views", NULL, NULL, TRUE);

static MYSQL_THDVAR_BOOL(use_manual_views, PLUGIN_VAR_OPCMDARG,
  "Also use materialized views with REFRESH MANUAL, which hold the data of "
  "their last refresh", NULL, NULL, FALSE);

static MYSQL_THDVAR_BOOL(use_foreign_keys, PLUGIN_VAR_OPCMDARG,
  "Use views with tables that the query does not have, when they are joined "
  "by foreign keys to unique keys. Wrong if foreign keys are violated "
  "(foreign_key_checks=0)", NULL, NULL, TRUE);

static MYSQL_THDVAR_BOOL(use_filter_tree, PLUGIN_VAR_OPCMDARG,
  "Find the candidate views with the filter tree; OFF tests every view",
  NULL, NULL, TRUE);

static MYSQL_THDVAR_BOOL(partial, PLUGIN_VAR_OPCMDARG,
  "Let a view replace some of the tables of a query, joined to the others",
  NULL, NULL, TRUE);

static MYSQL_THDVAR_BOOL(trace, PLUGIN_VAR_OPCMDARG,
  "Explain in notes why each view is or is not used", NULL, NULL, FALSE);

static struct st_mysql_sys_var *system_variables[]=
{
  MYSQL_SYSVAR(enabled),
  MYSQL_SYSVAR(use_manual_views),
  MYSQL_SYSVAR(use_foreign_keys),
  MYSQL_SYSVAR(use_filter_tree),
  MYSQL_SYSVAR(partial),
  MYSQL_SYSVAR(trace),
  NULL
};

static std::atomic<ulonglong> st_statements{0}, st_rewritten{0},
  st_candidates{0}, st_loads{0}, st_views{0};

template <std::atomic<ulonglong> *number>
static int show_number(MYSQL_THD, struct st_mysql_show_var *var, void *buff,
                       struct system_status_var *, enum enum_var_type)
{
  var->type= SHOW_ULONGLONG;
  var->value= buff;
  *(ulonglong*) buff= *number;
  return 0;
}

static struct st_mysql_show_var status_variables[]=
{
  SHOW_FUNC_ENTRY("statements", &show_number<&st_statements>),
  SHOW_FUNC_ENTRY("rewritten", &show_number<&st_rewritten>),
  SHOW_FUNC_ENTRY("candidates", &show_number<&st_candidates>),
  SHOW_FUNC_ENTRY("registry_loads", &show_number<&st_loads>),
  SHOW_FUNC_ENTRY("views", &show_number<&st_views>),
  {NULL, NULL, SHOW_UNDEF}
};

/* ------------------------------------------------------------------ */
/* Registry                                                            */
/* ------------------------------------------------------------------ */

typedef std::chrono::steady_clock Clock;

static struct
{
  std::mutex mutex;
  std::condition_variable cond;
  std::shared_ptr<const Registry> current;
  bool loading= false, stopping= false, joinable= false;
  Clock::time_point retry_at;           ///< After a load that failed
  pthread_t thread;
} loader;

/** The version of the registry that has no views: most servers have none, and
    their statements should not pay for it */
static std::atomic<uint64_t> no_views_version{~(uint64_t) 0};

/** The statement that computes the query block a view is made of. */
static std::string definition_sql(const Mview_def &def)
{
  std::string sql;
  const std::string where= def.where_sql.empty() ? "" :
                           " WHERE " + def.where_sql;
  if (!def.is_aggregate)
    return def.detail_select + " " + def.from_sql + where;
  std::string groups;
  for (size_t i= 0; i < def.group_exprs.size(); i++)
    groups+= (i ? ", " : "") + def.group_exprs[i];
  sql= "SELECT " + groups + (groups.empty() ? "" : ", ") + "count(*)";
  for (const Mview_agg_state &state : def.states)
    sql+= ", " + state.full_sql;
  sql+= " " + def.from_sql + where;
  if (!groups.empty())
    sql+= " GROUP BY " + groups;
  return sql;
}


/** What the select items of the definition are in the view table */
static bool describe_outputs(const Mview_def &def, View *view)
{
  const size_t columns= view->block.select.size();
  if (!def.is_aggregate)
  {
    for (const Select_item &item : view->block.select)
      view->outputs.push_back({View_output::PLAIN, item.name, -1});
    return false;
  }
  const size_t groups= def.group_exprs.size();
  if (columns != groups + 1 + def.states.size())
    return true;
  for (const std::string &column : def.view_group_columns)
    view->outputs.push_back({View_output::GROUP, column, -1});
  view->outputs.push_back({View_output::COUNT_STAR, def.count_column, -1});
  for (size_t i= 0; i < def.states.size(); i++)
  {
    const Mview_agg_state &state= def.states[i];
    view->outputs.push_back({View_output::STATE, state.column, (int) i});
    view->state_kinds.push_back(state.kind);
    view->state_count.push_back(state.count_state < 0 ? -1 :
                                (int) (groups + 1) + state.count_state);
  }
  return false;
}


/**
  Analyse one view.
  @retval true  it cannot be used (why)
*/
static bool analyse_view(THD *thd, const Mview_def &def, Catalog *catalog,
                         Registry *registry, View *view, std::string *why)
{
  view->db= def.db;
  view->name= def.name;
  view->epoch= def.epoch;
  view->refresh_mode= def.refresh_mode;
  view->is_aggregate= def.is_aggregate;
  view->time_zone_dependent= def.time_zone_dependent;
  for (const Mview_table &table : def.tables)
  {
    if (table.null_supplying)
    {
      *why= "outer joins";
      return true;
    }
  }

  const std::string sql= definition_sql(def);
  bool res= true;
  if (mview_parse(thd, sql.data(), sql.size(), false, [&](LEX *lex)
      {
        const Block_context context= {lex, 0, nullptr, false};
        res= make_block(thd, context, lex->first_select_lex(), catalog, true,
                        &view->block, why);
      }))
    *why= "the definition cannot be parsed";
  if (res)
    return true;
  if (describe_outputs(def, view))
  {
    *why= "the definition does not have the expected columns";
    return true;
  }

  std::vector<std::string> residuals;
  if (analyse_view_tables(thd, view, catalog, &residuals, why))
    return true;
  for (size_t i= 0; i < view->block.insts.size(); i++)
  {
    const Instance &in= view->block.insts[i];
    const int id= registry->intern(in.db + "." + in.table);
    view->source_key.push_back(id);
    if (view->in_hub[i])
      view->hub_key.push_back(id);
  }
  for (const std::string &sig : residuals)
    view->residual_key.push_back(registry->intern(sig));
  for (auto *key : {&view->source_key, &view->hub_key, &view->residual_key})
  {
    std::sort(key->begin(), key->end());
    key->erase(std::unique(key->begin(), key->end()), key->end());
  }
  /* The tables of the catalog do not outlive the load */
  for (Instance &in : view->block.insts)
    in.info= nullptr;
  return false;
}


static THD *create_session(void *stack_base)
{
  THD *thd= new THD(next_thread_id());
  thd->thread_stack= stack_base;
  thd->store_globals();
  thd->system_thread= SYSTEM_THREAD_GENERIC;
  thd->security_ctx->skip_grants();
  thd->set_command(COM_DAEMON);
  thd->real_id= pthread_self();
  thd->init_for_queries();
  thd->set_time();
  thd->mdl_context.set_preferred_victim();
  /* As the definitions were printed */
  thd->variables.sql_mode= 0;
  thd->variables.option_bits&= ~OPTION_BIN_LOG;
  thd->variables.option_bits|= OPTION_BIN_TMP_LOG_OFF;
  thd->variables.character_set_client= &my_charset_utf8mb4_general_ci;
  thd->variables.character_set_results= &my_charset_utf8mb4_general_ci;
  thd->variables.collation_connection= &my_charset_utf8mb4_general_ci;
  thd->update_charset();
  thd->variables.time_zone= my_tz_OFFSET0;
  /* Never wait long for a table: a statement may be waiting for us */
  thd->variables.lock_wait_timeout= 2;
  server_threads.insert(thd);
  THD_STAGE_INFO(thd, stage_init);
  return thd;
}


static void destroy_session(THD *thd)
{
  server_threads.erase(thd);
  thd->set_status_var_init(clear_for_new_connection);
  delete thd;
}


/** Add a view with common table expressions or derived tables, unless a hidden
    view of it cannot be used */
static void
add_text_view(const Mview_def &def,
              const std::map<std::pair<std::string, std::string>,
                             const Mview_def*> &views, Registry *registry)
{
  Text_view view;
  view.db= def.db;
  view.name= def.name;
  view.epoch= def.epoch;
  view.refresh_mode= def.refresh_mode;
  view.query_db= def.query_db;
  view.query_settings= def.query_settings;
  view.columns= def.user_columns;
  if (def.query_text.empty() ||
      normalize_text(def.query_text.data(), def.query_text.size(), &view.text))
    return;
  std::vector<const Mview_def*> members(1, &def);
  for (const std::string &name : def.hidden_views)
  {
    auto hidden= views.find({def.db, name});
    if (hidden == views.end() || hidden->second->unfilled ||
        !hidden->second->problem.empty() ||
        hidden->second->epoch != def.epoch)
      return;
    members.push_back(hidden->second);
  }
  for (const Mview_def *member : members)
  {
    if (member->is_copy)
      continue;
    view.time_zone_dependent|= member->time_zone_dependent;
    for (const Mview_table &table : member->tables)
    {
      const bool copy= !table.copy_of_table.empty();
      if (table.added || (table.hidden && !copy))
        continue;
      const std::string &table_db= copy ? table.copy_of_db : table.db;
      const std::string &name= copy ? table.copy_of_table : table.table;
      view.tables.insert({table_db, name});
      registry->intern(table_db + "." + name);
    }
  }
  registry->text_views.push_back(std::move(view));
}


/** Load and analyse every view; empty on failure */
static std::shared_ptr<Registry> load_registry(THD *thd)
{
  auto registry= std::make_shared<Registry>();
  registry->version= mview_registry_version;

  std::vector<Mview_def> defs;
  Mview_base_tables tables;
  thd->reset_for_next_command();
  const bool failed= mview_load_all(thd, &defs, &tables);
  trans_commit_stmt(thd);
  close_thread_tables(thd);
  thd->release_transactional_locks();
  if (failed)
  {
    if (!thd->killed)
      sql_print_warning("MVIEW_REWRITE: cannot load the materialized views, "
                        "and tries again: %s",
                        thd->is_error() ? thd->get_stmt_da()->message() : "");
    thd->clear_error();
    return nullptr;
  }

  Catalog catalog(thd, &registry->foreign_keys);
  std::map<std::pair<std::string, std::string>, const Mview_def*> by_name;
  for (const Mview_def &def : defs)
    by_name[{def.db, def.name}]= &def;
  for (const Mview_def &stored : defs)
  {
    if (stored.unfilled || !stored.problem.empty() || stored.is_copy)
      continue;
    if (!stored.hidden_views.empty())
      add_text_view(stored, by_name, registry.get());
    const Mview_def def= mview_query_definition(stored);
    if (std::any_of(def.tables.begin(), def.tables.end(),
                    [](const Mview_table &table) { return table.hidden; }))
      continue;
    View view;
    std::string why;
    if (analyse_view(thd, def, &catalog, registry.get(), &view, &why))
    {
      sql_print_information("MVIEW_REWRITE: materialized view %s.%s is not "
                            "used for queries: %s", def.db.c_str(),
                            def.name.c_str(), why.c_str());
      continue;
    }
    registry->views.push_back(std::move(view));
  }
  thd->clear_error();
  thd->release_transactional_locks();
  registry->tree.build(registry->views);
  return registry;
}


static void *loader_main(void *)
{
  std::shared_ptr<Registry> registry;
  if (!my_thread_init())
  {
    THD *thd= create_session(__builtin_frame_address(0));
    registry= load_registry(thd);
    destroy_session(thd);
  }
  {
    std::lock_guard<std::mutex> guard(loader.mutex);
    if (registry)
    {
      st_loads++;
      st_views= registry->views.size() + registry->text_views.size();
      no_views_version= registry->views.empty() &&
                        registry->text_views.empty() ? registry->version :
                        ~(uint64_t) 0;
      loader.current= registry;
    }
    else
      loader.retry_at= Clock::now() + std::chrono::seconds(1);
    loader.loading= false;
  }
  loader.cond.notify_all();
  my_thread_end();
  return NULL;
}


/** Start to load the views, unless that is being done */
static bool start_loader()
{
  if (loader.loading)
    return false;
  if (loader.stopping || Clock::now() < loader.retry_at)
    return true;
  if (loader.joinable)
    pthread_join(loader.thread, NULL);          // it has ended
  loader.joinable= false;
  if (mysql_thread_create(0, &loader.thread, NULL, loader_main, NULL))
    return true;
  loader.loading= loader.joinable= true;
  return false;
}


/**
  The current registry; loads it if it is out of date.
  @param outdated  this one is out of date, for another reason than its version
*/
static std::shared_ptr<const Registry>
get_registry(bool can_wait, const Registry *outdated)
{
  const uint64_t version= mview_registry_version;
  std::unique_lock<std::mutex> lock(loader.mutex);
  const auto usable= [&]
  {
    return loader.current && loader.current->version == version &&
           loader.current.get() != outdated;
  };
  if (usable())
    return loader.current;
  /* One that was started before the change does not help: look twice */
  for (uint i= 0; i < 2 && !usable(); i++)
  {
    if (start_loader() || !can_wait)
      return nullptr;
    if (!loader.cond.wait_for(lock, std::chrono::seconds(5),
                              [] { return !loader.loading; }))
      return nullptr;
  }
  return usable() ? loader.current : nullptr;
}

/* ------------------------------------------------------------------ */
/* The statement                                                       */
/* ------------------------------------------------------------------ */

static void push_note(THD *thd, const std::string &note)
{
  push_warning(thd, Sql_condition::WARN_LEVEL_NOTE, ER_UNKNOWN_ERROR,
               ("mview_rewrite: " + note).c_str());
}


/** Has the transaction of the session changed data (that the views do not
    show yet)? */
static bool transaction_has_changes(THD *thd)
{
  for (const Ha_trx_info *info= thd->transaction->all.ha_list; info;
       info= info->next())
    if (info->is_trx_read_write())
      return true;
  return thd->transaction->all.modified_non_trans_table;
}


/** Are the dates and times of the session those of UTC? */
static bool is_utc(const Time_zone *tz)
{
  if (tz == my_tz_UTC || tz == my_tz_OFFSET0 ||
      !strcmp(tz->get_name()->ptr(), "+00:00"))
    return true;
  if (tz != my_tz_SYSTEM || strcmp(system_time_zone, "UTC"))
    return false;
  /* POSIX allows any offset with this name */
  MYSQL_TIME time;
  tz->gmt_sec_to_TIME(&time, 1750000000);       // 2025-06-15 15:06:40
  return time.day == 15 && time.hour == 15 && time.minute == 6;
}


/** Do GROUP_CONCAT() and others give values of the length that they have in
    the views? */
static bool is_default_concat_length(THD *thd)
{
  return thd->variables.group_concat_max_len ==
         global_system_variables.group_concat_max_len;
}


/** The variables of the session that change the value of an expression are
    the ones that the views were computed with */
static const char *check_variables(THD *thd)
{
  const sql_mode_t modes= MODE_ANSI_QUOTES | MODE_NO_BACKSLASH_ESCAPES |
    MODE_ORACLE | MODE_NO_UNSIGNED_SUBTRACTION | MODE_PAD_CHAR_TO_FULL_LENGTH |
    MODE_EMPTY_STRING_IS_NULL | MODE_TIME_ROUND_FRACTIONAL |
    MODE_REAL_AS_FLOAT | MODE_HIGH_NOT_PRECEDENCE;
  if (thd->variables.sql_mode & modes)
    return "sql_mode ANSI_QUOTES, NO_BACKSLASH_ESCAPES, ORACLE or one that "
           "changes the value of expressions";
  if (thd->variables.div_precincrement != MVIEW_DIV_PRECISION_INCREMENT)
    return "div_precision_increment is not the default, which the views are "
           "computed with";
  const CHARSET_INFO *client= thd->variables.character_set_client;
  if (!is_supported_parser_charset(client) ||
      (client->mbmaxlen > 1 && strncmp(client->cs_name.str, "utf8", 4)))
    return "character_set_client is not UTF-8 or a character set of one byte";
  return NULL;
}


/**
  The session may have its statement rewritten.
  @returns NULL if it may, else why not
*/
static const char *check_session(THD *thd)
{
  if (thd->slave_thread || thd->system_thread || thd->mview_maintenance ||
      thd->bootstrap)
    return "a replication or system thread";
  if (thd->locked_tables_mode)
    return "LOCK TABLES";
  if (thd->in_sub_stmt)
    return "a statement of a stored function or trigger";
  if (thd->tx_isolation == ISO_SERIALIZABLE)
    return "the isolation level is SERIALIZABLE";
  if (transaction_has_changes(thd))
    return "the transaction has changed data that the views do not have";
  return check_variables(thd);
}


/** Explain in a note why the statement is not executed rewritten */
static void trace(THD *thd, const char *why)
{
  if (THDVAR(thd, trace))
    push_note(thd, std::string("not rewritten: ") + why);
}


/**
  What is_valid() needs to know about a rewrite, in one piece of memory: a
  byte for Rewrite::synchronous, and the strings of the tables, each one after
  its length (they may have any bytes).
*/
static std::string pack(const Rewrite &rewrite)
{
  std::string data(1, rewrite.synchronous ? '\1' : '\0');
  for (const Rewrite::Table &table : rewrite.tables)
    for (const std::string *s : {&table.db, &table.name, &table.version})
    {
      const size_t length= s->length();
      data.append(reinterpret_cast<const char*>(&length), sizeof(length));
      data.append(*s);
    }
  return data;
}


static std::vector<Rewrite::Table> unpack_tables(const char *data,
                                                 const char *end)
{
  std::vector<Rewrite::Table> tables;
  const auto next= [&]
  {
    size_t length;
    memcpy(&length, data, sizeof(length));
    data+= sizeof(length);
    const std::string s(data, length);
    data+= length;
    return s;
  };
  while (data < end)
  {
    Rewrite::Table table;
    table.db= next();
    table.name= next();
    table.version= next();
    tables.push_back(std::move(table));
  }
  return tables;
}


static int may_rewrite(MYSQL_THD thd,
                       unsigned long long state[MYSQL_QUERY_REWRITE_STATE_SIZE])
{
  if (!THDVAR(thd, enabled))
    return 0;
  if (const char *why= check_session(thd))
  {
    trace(thd, why);
    return 0;
  }
  st_statements++;
  if (no_views_version == mview_registry_version)
    return 0;
  state[0]= mview_registry_version;
  state[1]= mview_maintained_version;
  state[2]= THDVAR(thd, use_manual_views) |
            THDVAR(thd, use_foreign_keys) << 1 |
            THDVAR(thd, use_filter_tree) << 2 |
            THDVAR(thd, partial) << 3 | THDVAR(thd, trace) << 4 |
            is_utc(thd->variables.time_zone) << 5 |
            is_default_concat_length(thd) << 6;
  return 1;
}


/** The rewrite of a statement that is not a prepared one, until the server
    has used it */
static thread_local const char *direct_rewrite= nullptr;


static int rewrite(MYSQL_THD thd, const st_mysql_query_rewrite_query *query,
                   st_mysql_query_rewrite_result *result)
{
  const bool prepared= query->flags & MYSQL_QUERY_REWRITE_PREPARED;
  direct_rewrite= nullptr;
  /* wait for a load only if no lock of ours can hold anyone up */
  const bool can_wait= !thd->mdl_context.has_locks() &&
                       !thd->in_active_multi_stmt_transaction();
  Options options;
  /* The rewrite of a prepared statement does not depend on what the session
     has committed: is_valid() looks at that */
  options.sync_current= prepared || mview_session_is_applied(thd);
  options.use_manual= THDVAR(thd, use_manual_views);
  options.session_utc= is_utc(thd->variables.time_zone);
  options.default_concat_length= is_default_concat_length(thd);
  options.use_foreign_keys= THDVAR(thd, use_foreign_keys);
  options.use_filter_tree= THDVAR(thd, use_filter_tree);
  options.partial= THDVAR(thd, partial);
  options.trace= THDVAR(thd, trace);

  std::shared_ptr<const Registry> registry;
  std::vector<std::string> notes;
  Counters counters;
  Rewrite found;
  bool rewritten= false;
  /* Again, if the foreign keys of a table have to be read again */
  for (uint i= 0; i < 2; i++)
  {
    const std::shared_ptr<const Registry> previous= registry;
    registry= get_registry(can_wait, previous.get());
    if (!registry)
    {
      trace(thd, "the materialized views are being loaded");
      result->retry= true;
      return 0;
    }
    if (registry->views.empty() && registry->text_views.empty())
      return 0;
    notes.clear();
    found= Rewrite();
    Catalog catalog(thd, &registry->foreign_keys);
    rewritten= rewrite_statement(thd, thd->lex, query->text.str,
                                 query->text.length, prepared, *registry,
                                 &catalog, options, &found, &notes, &counters);
    result->retry= !rewritten && catalog.is_incomplete();
    if (!catalog.is_outdated())
      break;
  }
  st_candidates+= counters.candidates;
  for (const std::string &note : notes)
    push_note(thd, note);
  if (!rewritten)
    return 0;

  const std::string data= pack(found);
  const size_t params_size= found.params.size() * sizeof(unsigned);
  result->text.length= found.sql.length();
  result->text.str= thd->strmake(found.sql.data(), found.sql.length());
  /* Not NULL, which is for the same parameters in the same order */
  unsigned *params= reinterpret_cast<unsigned*>(thd->alloc(params_size + 1));
  result->data= thd->memdup(data.data(), data.length());
  result->data_length= data.length();
  if (!result->text.str || !params || !result->data)
    return 0;
  if (params_size)
    memcpy(params, found.params.data(), params_size);
  result->params= params;
  result->param_count= (unsigned) found.params.size();
  if (!prepared)
    direct_rewrite= result->text.str;
  return 1;
}


static int is_valid(MYSQL_THD thd, const void *data, size_t data_length)
{
  const char *packed= static_cast<const char*>(data);
  if (*packed && !mview_session_is_applied(thd))
  {
    trace(thd, "the MVIEW_REFRESH daemon has not applied the last "
               "transaction of this session yet");
    return 0;
  }
  /* This statement would fail, or have other columns */
  Catalog catalog(thd, (const Foreign_key_map*) nullptr);
  for (const Rewrite::Table &table : unpack_tables(packed + 1,
                                                   packed + data_length))
  {
    const Table_info *info= catalog.get(table.db, table.name);
    if (!info || info->version != table.version)
    {
      trace(thd, "a table is locked or has changed");
      return 0;
    }
    if (is_temporary(thd, table.db, table.name))
    {
      trace(thd, "the session has a temporary table with the name of a table");
      return 0;
    }
    if (!can_select(thd, table.db, table.name))
    {
      trace(thd, "no SELECT privilege on a table or a view");
      return 0;
    }
  }
  return 1;
}


static void executed(MYSQL_THD)
{
  direct_rewrite= nullptr;
  st_rewritten++;
}


static void rejected(MYSQL_THD thd, int missing, const char *reason)
{
  /* A view may be dropped at any time. Prepared statements may also have other
     columns. Anything else is an error of the plugin. */
  if (direct_rewrite && !missing)
  {
    sql_print_error("MVIEW_REWRITE: the statement on the materialized views "
                    "is not used, %s: %s", reason, direct_rewrite);
    direct_rewrite= nullptr;
    DBUG_ASSERT(0);
  }
  trace(thd, (std::string("the statement on the materialized views is not "
                          "used: ") + reason).c_str());
}

/* ------------------------------------------------------------------ */
/* The plugin                                                          */
/* ------------------------------------------------------------------ */

static int mview_rewrite_init(void *)
{
  if (opt_bootstrap)
    return 0;
  loader.stopping= false;
  return 0;
}


/** No session uses the plugin any more */

static int mview_rewrite_deinit(void *)
{
  bool join;
  {
    std::unique_lock<std::mutex> lock(loader.mutex);
    loader.stopping= true;
    join= loader.joinable;
    loader.joinable= false;
  }
  if (join)
    pthread_join(loader.thread, NULL);
  loader.current.reset();
  no_views_version= ~(uint64_t) 0;
  return 0;
}


static struct st_mariadb_query_rewrite mview_rewrite_plugin=
{
  MariaDB_QUERY_REWRITE_INTERFACE_VERSION,
  may_rewrite,
  rewrite,
  is_valid,
  executed,
  rejected
};

maria_declare_plugin(mview_rewrite)
{
  MariaDB_QUERY_REWRITE_PLUGIN,
  &mview_rewrite_plugin,
  "MVIEW_REWRITE",
  "Justin Swanhart and contributors",
  "Answers queries from materialized views (view matching of Goldstein and "
  "Larson, SIGMOD 2001)",
  PLUGIN_LICENSE_GPL,
  mview_rewrite_init,
  mview_rewrite_deinit,
  0x0100,
  status_variables,
  system_variables,
  "1.0",
  MariaDB_PLUGIN_MATURITY_ALPHA
}
maria_declare_plugin_end;
