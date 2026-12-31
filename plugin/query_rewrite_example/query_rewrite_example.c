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

/**
  @file
  An example of a query rewrite plugin, which the tests use.

  It replaces one statement, given in variables of the session:

    query_rewrite_example_query        the text of the statement
    query_rewrite_example_replacement  the statement to execute instead
    query_rewrite_example_params       for a prepared statement: a digit for
                                       every parameter of the replacement,
                                       the number of the original parameter;
                                       empty: the same parameters
    query_rewrite_example_valid        OFF: do not use the replacement now, found
                                       when it is about to be executed
*/

#include <my_global.h>
#include <string.h>
#include <mysql/plugin_query_rewrite.h>

static MYSQL_THDVAR_STR(query, PLUGIN_VAR_OPCMDARG | PLUGIN_VAR_MEMALLOC,
  "The statement to rewrite", NULL, NULL, NULL);
static MYSQL_THDVAR_STR(replacement, PLUGIN_VAR_OPCMDARG | PLUGIN_VAR_MEMALLOC,
  "The statement that is executed instead", NULL, NULL, NULL);
static MYSQL_THDVAR_STR(params, PLUGIN_VAR_OPCMDARG | PLUGIN_VAR_MEMALLOC,
  "The numbers of the parameters in the replacement", NULL, NULL, NULL);
static MYSQL_THDVAR_BOOL(valid, PLUGIN_VAR_OPCMDARG,
  "The replacement can be used in prepared statements", NULL, NULL, 1);

static struct st_mysql_sys_var *system_variables[]=
{
  MYSQL_SYSVAR(query),
  MYSQL_SYSVAR(replacement),
  MYSQL_SYSVAR(params),
  MYSQL_SYSVAR(valid),
  NULL
};

/* The tests have one session, so these need no lock */
static long asked, executed, rejected;
static char reason[100];

static struct st_mysql_show_var status_variables[]=
{
  {"query_rewrite_example_asked", &asked, SHOW_LONG},
  {"query_rewrite_example_executed", &executed, SHOW_LONG},
  {"query_rewrite_example_rejected", &rejected, SHOW_LONG},
  {"query_rewrite_example_reason", reason, SHOW_CHAR},
  {NULL, NULL, SHOW_UNDEF}
};


/* The variables of the session as a number */
static unsigned long long hash(const char *str, unsigned long long value)
{
  for (; str && *str; str++)
    value= (value ^ (unsigned char) *str) * 1099511628211ULL;
  return (value ^ 256) * 1099511628211ULL;
}


static int example_may_rewrite(MYSQL_THD thd, unsigned long long *state)
{
  const char *query= THDVAR(thd, query);
  if (!query || !*query || !THDVAR(thd, replacement))
    return 0;
  state[0]= hash(THDVAR(thd, params),
                 hash(THDVAR(thd, replacement),
                      hash(query, 14695981039346656037ULL)));
  return 1;
}


static int example_rewrite(MYSQL_THD thd,
                           const struct st_mysql_query_rewrite_query *query,
                           struct st_mysql_query_rewrite_result *result)
{
  const char *from= THDVAR(thd, query), *params= THDVAR(thd, params);
  asked++;
  if (strlen(from) != query->text.length ||
      memcmp(from, query->text.str, query->text.length))
    return 0;
  result->text.str= THDVAR(thd, replacement);
  result->text.length= strlen(result->text.str);
  if ((query->flags & MYSQL_QUERY_REWRITE_PREPARED) && params && *params)
  {
    size_t i, count= strlen(params);
    unsigned int *numbers= (unsigned int*) thd_alloc(thd, count *
                                                     sizeof(*numbers));
    if (!numbers)
      return 0;
    for (i= 0; i < count; i++)
      numbers[i]= (unsigned int) (params[i] - '0');
    result->params= numbers;
    result->param_count= (unsigned int) count;
  }
  /* is_valid() checks that it gets a copy of this */
  result->data= from;
  result->data_length= query->text.length;
  return 1;
}


static int example_is_valid(MYSQL_THD thd, const void *data,
                            size_t data_length)
{
  const char *from= THDVAR(thd, query);
  return THDVAR(thd, valid) && strlen(from) == data_length &&
         !memcmp(from, data, data_length);
}


static void example_executed(MYSQL_THD thd __attribute__((unused)))
{
  executed++;
}


static void example_rejected(MYSQL_THD thd __attribute__((unused)),
                             int missing __attribute__((unused)),
                             const char *why)
{
  rejected++;
  strncpy(reason, why, sizeof(reason) - 1);
}


static struct st_mariadb_query_rewrite query_rewrite_example=
{
  MariaDB_QUERY_REWRITE_INTERFACE_VERSION,
  example_may_rewrite,
  example_rewrite,
  example_is_valid,
  example_executed,
  example_rejected
};

maria_declare_plugin(query_rewrite_example)
{
  MariaDB_QUERY_REWRITE_PLUGIN,
  &query_rewrite_example,
  "query_rewrite_example",
  "Justin Swanhart",
  "Example of a query rewrite plugin",
  PLUGIN_LICENSE_GPL,
  NULL,
  NULL,
  0x0100,
  status_variables,
  system_variables,
  "1.0",
  MariaDB_PLUGIN_MATURITY_EXPERIMENTAL
}
maria_declare_plugin_end;
