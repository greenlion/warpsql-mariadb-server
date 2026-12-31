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

#ifndef MYSQL_PLUGIN_QUERY_REWRITE_INCLUDED
#define MYSQL_PLUGIN_QUERY_REWRITE_INCLUDED

/**
  @file

  Query Rewrite Plugin API.

  This file defines the API for server plugins that replace the text of a
  statement before it is executed.
*/

#include <mysql/plugin.h>

/**
   @defgroup query_rewrite_plugin_data Query Rewrite Plugin
   @ingroup plugin_types
   API for Query Rewrite plugin. (@ref MariaDB_QUERY_REWRITE_INTERFACE_VERSION)

   The server offers every SELECT statement of a client, after it was parsed
   and before its tables are opened, and every prepared SELECT when it is
   executed. (Statements of stored programs, of replication and of other
   internal threads are not offered.) EXPLAIN SELECT is offered too, so that
   it shows the plan of the statement that would be executed.

   The plugins are asked in the order in which they were loaded. The first one
   that returns a statement ends the search; its statement is not offered
   again. The statement of the plugin must be a SELECT as well. It is parsed
   and executed like any statement of the client, with the privileges of the
   client. Logs, PROCESSLIST and the binary log show the original statement,
   and SHOW WARNINGS has a note with the one that was executed.

   If the new statement cannot be used, then the original one is executed: if
   it cannot be parsed, or if a table or a column of it does not exist, also
   when that is found while it is executed and nothing was sent yet. Any other
   error of the new statement is an error of the statement of the client.

   Functions that are optional can be NULL. All of them are called by the
   thread of the client, and by many threads at the same time. UNINSTALL waits
   for them, so they should not wait for long. SQL that they execute is not
   offered to the plugins. While a plugin of this type is loaded or unloaded,
   statements are executed as they are.

   Results in the query cache are found by the text of the original statement,
   before the plugins are asked. The result of a rewritten statement is not
   stored there.
   @{
*/

#ifdef __cplusplus
extern "C" {
#endif

/** API for query rewrite plugins */
#define MariaDB_QUERY_REWRITE_INTERFACE_VERSION 0x0100

/** The number of values in the state of a session */
#define MYSQL_QUERY_REWRITE_STATE_SIZE 4

/** st_mysql_query_rewrite_query::flags: a prepared statement. The result may
    be used for many executions. */
#define MYSQL_QUERY_REWRITE_PREPARED 1U

/** The statement that may be rewritten */
struct st_mysql_query_rewrite_query
{
  MYSQL_CONST_LEX_STRING text;          /**< The text of the statement */
  MYSQL_CONST_LEX_STRING db;            /**< Default database; may be NULL */
  const struct charset_info_st *charset; /**< Character set of the text */
  unsigned int flags;                   /**< MYSQL_QUERY_REWRITE_... */
  unsigned int param_count;             /**< Number of parameters (?) */
};

/**
  The statement to execute instead.

  The members are zero when the plugin is called. The memory that they refer
  to must stay valid until the end of the call for the thread; the server
  copies it. thd_alloc() is a good way to get it.
*/
struct st_mysql_query_rewrite_result
{
  /** The new statement, in the character set of the original one */
  MYSQL_CONST_LEX_STRING text;
  /**
    For a prepared statement: for every parameter of the new statement, the
    number of the parameter of the original one that has its value, from 0.
    NULL if they are the same parameters in the same order.
  */
  const unsigned int *params;
  unsigned int param_count;             /**< Number of elements of params */
  /** Anything that is_valid() needs to know about the new statement */
  const void *data;
  size_t data_length;                   /**< Length of data in bytes */
  /**
    For a prepared statement that was not rewritten: ask again at the next
    execution, and not only when the state of the session has changed
  */
  int retry;
};

/** Query rewrite plugin descriptor */
struct st_mariadb_query_rewrite
{
  int interface_version;                /**< version plugin uses */

  /**
    Optional. A quick test whether the statements of the session may be
    rewritten now.

    @param thd         the session
    @param[out] state  everything that the result of rewrite() depends on,
                       except for the statement: such as system variables of
                       the plugin and the version of its rules. While it is
                       the same, prepared statements keep what rewrite()
                       returned. The values are 0 before the call.
    @retval 0          no
  */
  int (*may_rewrite)(MYSQL_THD thd,
                     unsigned long long state[MYSQL_QUERY_REWRITE_STATE_SIZE]);

  /**
    Rewrite a statement.

    A plugin that is compiled with the internal headers of the server finds
    the parse tree in thd->lex. It is not resolved and must not be changed.

    @retval 0          not rewritten
    @retval 1          rewritten; the result has the new statement
  */
  int (*rewrite)(MYSQL_THD thd,
                 const struct st_mysql_query_rewrite_query *query,
                 struct st_mysql_query_rewrite_result *result);

  /**
    Optional. Can the new statement be executed now. Called before every
    execution of a prepared statement. For any other statement, called when the
    tables of the new statement are open and locked, before they are read: they
    may have changed since the call of rewrite().

    @param data        a copy of st_mysql_query_rewrite_result::data; aligned
                       for any type
    @retval 0          no: execute the original statement this time
  */
  int (*is_valid)(MYSQL_THD thd, const void *data, size_t data_length);

  /** Optional. A rewritten statement was executed. */
  void (*executed)(MYSQL_THD thd);

  /**
    Optional. The server does not use the statement that rewrite() returned.
    @param missing     1: a table or a column of the statement does not exist,
                       which may be another one than when it was rewritten
    @param reason      why, in English
  */
  void (*rejected)(MYSQL_THD thd, int missing, const char *reason);
};

#ifdef __cplusplus
}
#endif

/** @} */

#endif /* MYSQL_PLUGIN_QUERY_REWRITE_INCLUDED */
