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

#ifndef SQL_QUERY_REWRITE_INCLUDED
#define SQL_QUERY_REWRITE_INCLUDED

/**
  @file
  The use of query rewrite plugins (include/mysql/plugin_query_rewrite.h) for
  statements and prepared statements.
*/

#include <atomic>
#include <functional>
#include <mysql/plugin_query_rewrite.h>
#include "sql_class.h"

#define MAX_QUERY_REWRITE_PLUGINS 8

/** The number of plugins that are loaded */
extern std::atomic<uint> query_rewrite_plugins;

/** Costs nothing if there is no plugin */
static inline bool query_rewrite_is_active()
{
  return unlikely(query_rewrite_plugins.load(std::memory_order_relaxed) != 0);
}

/**
  What the result of the plugins for a statement depends on. When it changes,
  a prepared statement is offered again.
*/
struct Query_rewrite_state
{
  uint version;                         ///< Changes with the list of plugins
  uint willing;                         ///< Bitmap: may_rewrite()
  ulonglong values[MAX_QUERY_REWRITE_PLUGINS][MYSQL_QUERY_REWRITE_STATE_SIZE];
  Query_rewrite_state() { bzero((void*) this, sizeof(*this)); }
  bool operator==(const Query_rewrite_state &other) const
  { return !memcmp((void*) this, (void*) &other, sizeof(*this)); }
};

/** A copy of what a plugin returned */
struct Query_rewrite
{
  LEX_CSTRING sql= {NULL, 0};
  uint *params= NULL;                   ///< NULL: the same parameters
  uint param_count= 0;
  void *data= NULL;
  size_t data_length= 0;
  bool retry= false;
  uint plugin= 0;                       ///< Valid for one state.version
};

/**
  Calls the plugins. They are not unloaded while there is an object.
*/
class Query_rewriter
{
  bool m_locked;
  static const st_mariadb_query_rewrite *descriptor(uint plugin);
public:
  Query_rewriter();
  ~Query_rewriter();
  Query_rewriter(const Query_rewriter&)= delete;
  Query_rewriter &operator=(const Query_rewriter&)= delete;

  /** Does any plugin want to see the statements of the session */
  bool may_rewrite(THD *thd, Query_rewrite_state *state) const;
  /**
    Offer the statement in thd->lex to the plugins.
    @param root      for the result
    @retval true     rewritten
  */
  bool rewrite(THD *thd, const Query_rewrite_state &state,
               const LEX_CSTRING &text, uint flags, uint param_count,
               MEM_ROOT *root, Query_rewrite *result) const;
  /** Can the plugins be used, and are they those of the state */
  bool is_same_list(const Query_rewrite_state &state) const;
  bool is_valid(THD *thd, const Query_rewrite &rewrite) const;
  /** @param state  of the time of the rewrite: the plugin may be gone */
  void executed(THD *thd, const Query_rewrite &rewrite,
                const Query_rewrite_state &state) const;
  void rejected(THD *thd, const Query_rewrite &rewrite,
                const char *reason) const;
  /** A table or a column did not exist when the statement was executed */
  void missing(THD *thd, const Query_rewrite &rewrite,
               const Query_rewrite_state &state) const;
};


/**
  Made before the execution of a rewritten statement: tells whether it failed
  in a way that allows to execute the original one.
*/
class Query_rewrite_attempt
{
  uint m_packets;
  bool m_invalid= false;
  static uint packets(THD *thd);
public:
  /** Set only for statements that are not prepared ones: those were validated,
      and notice a change of their tables themselves */
  const Query_rewrite *rewrite= nullptr;
  const Query_rewrite_state *state= nullptr;
  /**
    The tables are open and locked: is the statement still valid.
    @retval true  no; an error is set, and is_invalid() is true
  */
  bool check(THD *thd);
  /** It was not executed, as it was not valid any more */
  bool is_invalid() const { return m_invalid; }
  Query_rewrite_attempt(THD *thd) :m_packets(packets(thd)) {}
  /**
    A table or a column does not exist, and the statement had no effect.
    @param lex  of the rewritten statement
  */
  bool is_missing(THD *thd, const LEX *lex) const;
};

void query_rewrite_init();
void query_rewrite_destroy();

/**
  Offer the statement in thd->lex, a SELECT that is parsed and not resolved, to
  the plugins, and execute the one that they return or the original one.
  @returns as mysql_execute_command()
*/
int query_rewrite_execute(THD *thd);

/**
  To be called when a SELECT has opened and locked its tables.
  @retval true  do not execute it: error (query_rewrite_execute() handles it)
*/
static inline bool query_rewrite_tables_are_open(THD *thd)
{
  Query_rewrite_attempt *attempt= thd->m_query_rewrite_attempt;
  if (likely(!attempt))
    return false;
  thd->m_query_rewrite_attempt= nullptr;        // not for other statements
  return attempt->check(thd);
}

/** Note the statement that is executed */
void push_query_rewrite_note(THD *thd, const LEX_CSTRING &sql);

/**
  Parse a statement into a LEX of its own and call the function with it in
  thd->lex. Errors and warnings are not reported.
  @param placeholders  it may have parameters (?)
  @retval true  it does not parse
*/
bool query_rewrite_parse(THD *thd, const char *sql, size_t length,
                         const std::function<void()> &function,
                         bool placeholders= true);

#endif /* SQL_QUERY_REWRITE_INCLUDED */
