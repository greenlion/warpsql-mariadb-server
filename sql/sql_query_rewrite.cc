/* Copyright (c) 2026, Justin Swanhart.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1335  USA */

#include "mariadb.h"
#include "sql_priv.h"
#include "sql_class.h"
#include "sql_lex.h"
#include "sql_parse.h"
#include "sql_plugin.h"
#include "sql_query_rewrite.h"
#include "mysqld.h"

std::atomic<uint> query_rewrite_plugins{0};

/** Protects the variables below. Readers are preferred. */
static mysql_prlock_t LOCK_query_rewrite;
static const st_plugin_int *loaded_plugins[MAX_QUERY_REWRITE_PLUGINS];
static uint plugins_version= 0;

/**
  The number of threads that change the list. Sessions do not use the plugins
  then: there may always be one that does, and the change would never be made.
  They cannot wait for it either, as they may have metadata locks that a
  session that uses a plugin waits for.
*/
static std::atomic<uint> list_changes{0};

/** SQL that a plugin executes, also in another THD, is not offered to it */
static thread_local bool in_query_rewrite= false;


void query_rewrite_init()
{
  mysql_prlock_init(key_rwlock_LOCK_query_rewrite, &LOCK_query_rewrite);
}


void query_rewrite_destroy()
{
  mysql_prlock_destroy(&LOCK_query_rewrite);
}


static void lock_plugin_list()
{
  list_changes++;
  mysql_prlock_wrlock(&LOCK_query_rewrite);
}


static void unlock_plugin_list()
{
  mysql_prlock_unlock(&LOCK_query_rewrite);
  list_changes--;
}


int initialize_query_rewrite_plugin(void *plugin_)
{
  st_plugin_int *plugin= static_cast<st_plugin_int*>(plugin_);
  const st_mariadb_query_rewrite *info=
    static_cast<st_mariadb_query_rewrite*>(plugin->plugin->info);

  if (!info->rewrite)
  {
    sql_print_error("Plugin '%s' has no function to rewrite statements",
                    plugin->name.str);
    return 1;
  }
  if (plugin->plugin->init)
    if (int error= plugin->plugin->init(plugin))
      return error;

  lock_plugin_list();
  const uint count= query_rewrite_plugins;
  const bool full= count == MAX_QUERY_REWRITE_PLUGINS;
  if (!full)
  {
    loaded_plugins[count]= plugin;
    query_rewrite_plugins= count + 1;
    plugins_version++;
  }
  unlock_plugin_list();
  if (full)
  {
    sql_print_error("Plugin '%s': there are already %u query rewrite plugins",
                    plugin->name.str, count);
    if (plugin->plugin->deinit)
      plugin->plugin->deinit(plugin);
  }
  return full;
}


int finalize_query_rewrite_plugin(void *plugin_)
{
  st_plugin_int *plugin= static_cast<st_plugin_int*>(plugin_);
  lock_plugin_list();                   // no session uses it after this
  uint kept= 0;
  for (uint i= 0; i < query_rewrite_plugins; i++)
    if (loaded_plugins[i] != plugin)
      loaded_plugins[kept++]= loaded_plugins[i];
  query_rewrite_plugins= kept;
  plugins_version++;
  unlock_plugin_list();
  return plugin->plugin->deinit ? plugin->plugin->deinit(plugin) : 0;
}


Query_rewriter::Query_rewriter()
 :m_locked(query_rewrite_is_active() && !in_query_rewrite && !list_changes)
{
  if (m_locked)
  {
    mysql_prlock_rdlock(&LOCK_query_rewrite);
    in_query_rewrite= true;
  }
}


Query_rewriter::~Query_rewriter()
{
  if (m_locked)
  {
    in_query_rewrite= false;
    mysql_prlock_unlock(&LOCK_query_rewrite);
  }
}


const st_mariadb_query_rewrite *Query_rewriter::descriptor(uint plugin)
{
  DBUG_ASSERT(plugin < query_rewrite_plugins);
  return static_cast<const st_mariadb_query_rewrite*>
         (loaded_plugins[plugin]->plugin->info);
}


bool Query_rewriter::may_rewrite(THD *thd, Query_rewrite_state *state) const
{
  if (!m_locked || thd->system_thread != NON_SYSTEM_THREAD ||
      thd->slave_thread || opt_bootstrap)
    return false;
  state->version= plugins_version;
  for (uint i= 0; i < query_rewrite_plugins; i++)
  {
    const st_mariadb_query_rewrite *plugin= descriptor(i);
    if (!plugin->may_rewrite || plugin->may_rewrite(thd, state->values[i]))
      state->willing|= 1U << i;
  }
  return state->willing != 0;
}


bool Query_rewriter::rewrite(THD *thd, const Query_rewrite_state &state,
                             const LEX_CSTRING &text, uint flags,
                             uint param_count, MEM_ROOT *root,
                             Query_rewrite *result) const
{
  DBUG_ASSERT(m_locked);
  st_mysql_query_rewrite_query query;
  query.text= {text.str, text.length};
  query.db= {thd->db.str, thd->db.length};
  query.charset= thd->variables.character_set_client;
  query.flags= flags;
  query.param_count= param_count;

  for (uint i= 0; i < query_rewrite_plugins; i++)
  {
    if (!(state.willing & (1U << i)))
      continue;
    st_mysql_query_rewrite_result res;
    bzero(&res, sizeof(res));
    const bool rewritten= descriptor(i)->rewrite(thd, &query, &res);
    if (thd->is_error())
    {
      /* The plugin cannot make the statement fail */
      if (!thd->killed)
        thd->clear_error();
      return false;
    }
    if (!rewritten)
    {
      result->retry|= res.retry != 0;
      continue;
    }

    result->plugin= i;
    result->sql= {strmake_root(root, res.text.str, res.text.length),
                  res.text.length};
    result->param_count= res.params ? res.param_count : param_count;
    result->data_length= res.data_length;
    if (!result->sql.str ||
        (res.params && res.param_count &&
         !(result->params= (uint*) memdup_root(root, res.params,
                                               res.param_count *
                                               sizeof(uint)))) ||
        (res.data_length &&
         !(result->data= memdup_root(root, res.data, res.data_length))))
      return false;
    if (res.params)
      for (uint p= 0; p < res.param_count; p++)
        if (res.params[p] >= param_count)
        {
          rejected(thd, *result, "it has a parameter that does not exist");
          return false;
        }
    return true;
  }
  return false;
}


bool Query_rewriter::is_same_list(const Query_rewrite_state &state) const
{
  return m_locked && state.version == plugins_version;
}


bool Query_rewriter::is_valid(THD *thd, const Query_rewrite &rewrite) const
{
  const st_mariadb_query_rewrite *plugin= descriptor(rewrite.plugin);
  return !plugin->is_valid ||
         plugin->is_valid(thd, rewrite.data, rewrite.data_length);
}


void Query_rewriter::executed(THD *thd, const Query_rewrite &rewrite,
                              const Query_rewrite_state &state) const
{
  if (!is_same_list(state))
    return;
  const st_mariadb_query_rewrite *plugin= descriptor(rewrite.plugin);
  if (plugin->executed)
    plugin->executed(thd);
}


void Query_rewriter::rejected(THD *thd, const Query_rewrite &rewrite,
                              const char *reason) const
{
  const st_mariadb_query_rewrite *plugin= descriptor(rewrite.plugin);
  if (plugin->rejected)
    plugin->rejected(thd, 0, reason);
}


void Query_rewriter::missing(THD *thd, const Query_rewrite &rewrite,
                             const Query_rewrite_state &state) const
{
  if (!is_same_list(state))
    return;
  const st_mariadb_query_rewrite *plugin= descriptor(rewrite.plugin);
  if (plugin->rejected)
    plugin->rejected(thd, 1, "a table or a column of it does not exist");
}


bool query_rewrite_parse(THD *thd, const char *sql, size_t length,
                         const std::function<void()> &function,
                         bool placeholders)
{
  MEM_ROOT root;
  init_sql_alloc(key_memory_prepared_statement_main_mem_root, &root,
                 thd->variables.query_alloc_block_size, 0,
                 MYF(MY_THREAD_SPECIFIC));
  char *text= strmake_root(&root, sql, length);
  Parser_state parser_state;
  if (!text || parser_state.init(thd, text, length))
  {
    free_root(&root, MYF(0));
    return true;
  }
  parser_state.m_lip.stmt_prepare_mode= placeholders;
  parser_state.m_lip.multi_statements= false;

  Query_arena arena(&root, Query_arena::STMT_INITIALIZED), backup_arena;
  Query_arena *stmt_arena= thd->stmt_arena;
  thd->set_n_backup_active_arena(&arena, &backup_arena);
  thd->stmt_arena= &arena;
  LEX *old_lex= thd->lex;
  const THD::used_t used= thd->used;
  Diagnostics_area *da= thd->get_stmt_da();
  Diagnostics_area parse_da(thd->query_id, false, true);
  thd->set_stmt_da(&parse_da);
  bool res;
  {
    LEX lex;
    thd->lex= &lex;
    lex_start(thd);
    /* Parameters know their position in the text of the statement */
    const CSET_STRING query= thd->query_string;
    thd->set_query(text, length);
    res= parse_sql(thd, &parser_state, NULL) || thd->is_error();
    thd->set_query(query);
    thd->set_stmt_da(da);
    thd->used= used;
    if (!res)
      function();
    lex_end(&lex);
    delete lex.result;
    lex.result= NULL;
    thd->lex= old_lex;
  }
  thd->stmt_arena= stmt_arena;
  thd->restore_active_arena(&arena, &backup_arena);
  arena.free_items();
  free_root(&root, MYF(0));
  return res;
}


/** Parse a statement into thd->lex */
static bool parse_again(THD *thd, const char *sql, size_t length)
{
  Parser_state parser_state;
  char *text= thd->strmake(sql, length);
  if (!text || parser_state.init(thd, text, length))
    return true;
  parser_state.m_lip.multi_statements= false;
  thd->end_statement();
  lex_start(thd);
  return parse_sql(thd, &parser_state, NULL) || thd->is_error();
}


/** Go back to the statement of the client */
static bool parse_original(THD *thd, bool more_results)
{
  if (parse_again(thd, thd->query(), thd->query_length()))
    return true;
  if (more_results)
    thd->lex->safe_to_cache_query= 0;
  thd->lex->set_trg_event_type_for_tables();
  return false;
}


int query_rewrite_execute(THD *thd)
{
  const bool more_results= thd->server_status & SERVER_MORE_RESULTS_EXISTS;
  Query_rewrite_state state;
  Query_rewrite rewrite;
  {
    Query_rewriter rewriter;
    const LEX_CSTRING text= {thd->query(), thd->query_length()};
    const char *reason= NULL;
    if (rewriter.may_rewrite(thd, &state) &&
        rewriter.rewrite(thd, state, text, 0, 0, thd->mem_root, &rewrite))
    {
      /* Neither errors nor warnings of a statement that is not executed */
      Diagnostics_area *da= thd->get_stmt_da();
      Diagnostics_area parse_da(thd->query_id, false, true);
      thd->set_stmt_da(&parse_da);
      if (parse_again(thd, rewrite.sql.str, rewrite.sql.length))
        reason= "it cannot be parsed";
      else if (thd->lex->sql_command != SQLCOM_SELECT)
        reason= "it is not a SELECT statement";
      thd->set_stmt_da(da);
      if (reason)
      {
        rewriter.rejected(thd, rewrite, reason);
        if (parse_original(thd, more_results))
          return 1;
      }
    }
    else
      reason= "";
    if (reason)
      rewrite.sql.str= NULL;
  }
  if (!rewrite.sql.str)
    return mysql_execute_command(thd);

  /* The query cache does not know the tables that are not read any more */
  thd->lex->safe_to_cache_query= 0;
  thd->lex->set_trg_event_type_for_tables();
  push_query_rewrite_note(thd, rewrite.sql);

  Query_rewrite_attempt attempt(thd);
  attempt.rewrite= &rewrite;
  attempt.state= &state;
  thd->m_query_rewrite_attempt= &attempt;
  const int error= mysql_execute_command(thd);
  thd->m_query_rewrite_attempt= nullptr;
  if (!attempt.is_invalid() && !attempt.is_missing(thd, thd->lex))
  {
    Query_rewriter().executed(thd, rewrite, state);
    return error;
  }

  /* What dispatch_command() and mysql_parse() do after a statement */
  thd->clear_error();
  thd->get_stmt_da()->clear_warning_info(thd->query_id);
  thd->Item_change_list::rollback_item_tree_changes();
  thd->lex->restore_set_statement_var();
  delete_explain_query(thd->lex);
  delete thd->opt_ctx_recorder;
  thd->opt_ctx_recorder= NULL;
  delete thd->opt_ctx_replay;
  thd->opt_ctx_replay= NULL;
  if (!attempt.is_invalid())
    Query_rewriter().missing(thd, rewrite, state);
  return parse_original(thd, more_results) ? 1 : mysql_execute_command(thd);
}


bool Query_rewrite_attempt::check(THD *thd)
{
  Query_rewriter rewriter;
  if (rewriter.is_same_list(*state) && rewriter.is_valid(thd, *rewrite))
    return false;
  m_invalid= true;
  thd->get_stmt_da()->set_error_status(ER_NEED_REPREPARE);
  return true;
}


uint Query_rewrite_attempt::packets(THD *thd)
{
#ifdef EMBEDDED_LIBRARY
  return 0;
#else
  return thd->net.pkt_nr;
#endif
}


bool Query_rewrite_attempt::is_missing(THD *thd, const LEX *lex) const
{
#ifdef EMBEDDED_LIBRARY
  return false;                         // not known what the client has got
#else
  if (!thd->is_error() || thd->is_fatal_error || thd->killed ||
      packets(thd) != m_packets)
    return false;
  const uint error= thd->get_stmt_da()->sql_errno();
  /* A stored function or a file may have been written */
  return (error == ER_NO_SUCH_TABLE || error == ER_BAD_FIELD_ERROR) &&
         !lex->uses_stored_routines() && !lex->exchange;
#endif
}


void push_query_rewrite_note(THD *thd, const LEX_CSTRING &sql)
{
  /* Not limited to the length of a formatted message */
  const char *format= ER_THD(thd, ER_QUERY_REWRITTEN);
  const char *place= strstr(format, "%s");
  if (!place)
    return;
  StringBuffer<512> text(system_charset_info);
  uint errors;
  String converted;
  if (converted.copy(sql.str, sql.length, thd->variables.character_set_client,
                     system_charset_info, &errors) ||
      text.append(format, place - format) || text.append(converted) ||
      text.append(place + 2, strlen(place + 2)))
    return;
  push_warning(thd, Sql_condition::WARN_LEVEL_NOTE, ER_QUERY_REWRITTEN,
               text.c_ptr_safe());
}
