// myloader --deferred-objects: each element type either stays in CREATE TABLE
// or is added later in its own ALTER TABLE. The legacy splitter is unchanged.
#include <glib.h>
#include <string.h>

#include "common.h"

GList       *optimize_key_engines = NULL;
gchar        identifier_quote_character = BACKTICK;
const char  *identifier_quote_character_str = "`";
extern guint optimize_keys_batchsize;

static int split_deferred(const gchar *statement, guint defer_mask, guint drop_mask, GString *create_table, GString *alter_table, GString *alter_constraint)
{
  gchar *s = g_strdup(statement);
  gchar  table[] = "t";
  int    flag = global_process_create_table_statement_deferred(s, create_table, alter_table, alter_constraint, table, defer_mask, drop_mask, NULL, NULL);
  g_free(s);
  return flag;
}

static void expect_deferred(const gchar *statement, guint defer_mask, guint drop_mask, const gchar *expected_create, const gchar *expected_indexes, const gchar *expected_constraints, int expected_flags)
{
  GString *create_table = g_string_new(NULL);
  GString *alter_table = g_string_new(NULL);
  GString *alter_constraint = g_string_new(NULL);
  int      flag = split_deferred(statement, defer_mask, drop_mask, create_table, alter_table, alter_constraint);
  g_assert_cmpstr(create_table->str, ==, expected_create);
  g_assert_cmpstr(alter_table->str, ==, expected_indexes);
  g_assert_cmpstr(alter_constraint->str, ==, expected_constraints);
  g_assert_cmpint(flag & (IS_ALTER_TABLE_PRESENT | INCLUDE_CONSTRAINT | IS_TRX_TABLE), ==, expected_flags);
  g_string_free(create_table, TRUE);
  g_string_free(alter_table, TRUE);
  g_string_free(alter_constraint, TRUE);
}

#define CREATE_HEAD "CREATE TABLE `t` (\n"                          \
                    "  `id` int NOT NULL AUTO_INCREMENT,\n"          \
                    "  `a` int DEFAULT NULL,\n"                      \
                    "  `b` varchar(20) DEFAULT NULL,\n"              \
                    "  `g` geometry NOT NULL,\n"
#define PK "  PRIMARY KEY (`id`)"
#define UK "  UNIQUE KEY `uk_a` (`a`)"
#define KEY_B "  KEY `k_b` (`b`)"
#define KEY_A "  KEY `k_a` (`a`)"
#define KEY_ID "  KEY `k_id` (`id`)"
#define FT1 "  FULLTEXT KEY `ft_b` (`b`)"
#define FT2 "  FULLTEXT KEY `ft_b2` (`b`)"
#define SP "  SPATIAL KEY `sp_g` (`g`)"
#define CHK "  CONSTRAINT `t_chk` CHECK ((`a` > 0))"
#define FK "  CONSTRAINT `t_fk` FOREIGN KEY (`a`) REFERENCES `p` (`id`)"
#define UK_CONSTRAINT "  CONSTRAINT `uk_c` UNIQUE (`a`)"
#define TABLE_TAIL ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;"
#define STMT CREATE_HEAD PK ",\n" UK ",\n" KEY_B ",\n" KEY_A ",\n" FT1 ",\n" FT2 ",\n" SP ",\n" CHK ",\n" FK "\n" TABLE_TAIL

// finish_alter_table() strips one trailing comma and closes the statement.
#define ALTER_BEGIN "ALTER TABLE `t` \n ADD"
#define ALTER_END ";\n"

int main(void)
{
  guint    mask = 0;
  gchar   *error = NULL;
  GString *create_table = NULL;
  GString *alter_table = NULL;
  GString *alter_constraint = NULL;
  gchar   *legacy = NULL;
  int      flag = 0;

  optimize_key_engines = g_list_append(NULL, g_strdup("InnoDB"));

  g_assert_true(parse_deferred_objects(NULL, &mask, &error));
  g_assert_cmpuint(mask, ==, DEFER_OBJECTS_DEFAULT);
  g_assert_null(error);
  g_assert_true(parse_deferred_objects("", &mask, &error));
  g_assert_cmpuint(mask, ==, 0);
  g_assert_true(parse_deferred_objects(" secondary , FULLTEXT,Foreign ", &mask, &error));
  g_assert_cmpuint(mask, ==, (DEFER_SECONDARY | DEFER_FULLTEXT | DEFER_FOREIGN));
  g_assert_true(parse_deferred_objects("UNIQUE,UNIQUE", &mask, &error));
  g_assert_cmpuint(mask, ==, DEFER_UNIQUE);
  g_assert_true(parse_deferred_objects("PRIMARY,CHECK,SPATIAL", &mask, &error));
  g_assert_cmpuint(mask, ==, (DEFER_PRIMARY | DEFER_CHECK | DEFER_SPATIAL));
  g_assert_false(parse_deferred_objects("SECONDARY,NOT_A_TYPE", &mask, &error));
  g_assert_nonnull(error);
  g_assert_true(strstr(error, "NOT_A_TYPE") != NULL);
  g_free(error);
  error = NULL;
  // A failed parse does not write the mask.
  g_assert_cmpuint(mask, ==, (DEFER_PRIMARY | DEFER_CHECK | DEFER_SPATIAL));

  // Default: UNIQUE, PRIMARY and CHECK stay inline. Every other deferred type
  // gets its own ALTER, and each FULLTEXT index gets its own statement.
  expect_deferred(STMT, DEFER_OBJECTS_DEFAULT, 0,
      CREATE_HEAD PK ",\n" UK ",\n" CHK "\n" TABLE_TAIL "\n",
      ALTER_BEGIN KEY_B ",\n ADD" KEY_A ALTER_END ALTER_BEGIN SP ALTER_END ALTER_BEGIN FT1 ALTER_END ALTER_BEGIN FT2 ALTER_END,
      ALTER_BEGIN FK ALTER_END,
      IS_ALTER_TABLE_PRESENT | INCLUDE_CONSTRAINT | IS_TRX_TABLE);

  // Keep UNIQUE inline is the default. Listing it defers it, on its own ALTER,
  // including a UNIQUE written as CONSTRAINT ... UNIQUE.
  expect_deferred(CREATE_HEAD PK ",\n" UK_CONSTRAINT ",\n" KEY_B "\n" TABLE_TAIL, DEFER_UNIQUE, 0,
      CREATE_HEAD PK ",\n" KEY_B "\n" TABLE_TAIL "\n",
      ALTER_BEGIN UK_CONSTRAINT ALTER_END,
      "",
      IS_ALTER_TABLE_PRESENT | IS_TRX_TABLE);

  // CHECK and FOREIGN are separate constraint statements, not one ALTER.
  expect_deferred(CREATE_HEAD PK ",\n" CHK ",\n" FK "\n" TABLE_TAIL, DEFER_CHECK | DEFER_FOREIGN, 0,
      CREATE_HEAD PK "\n" TABLE_TAIL "\n",
      "",
      ALTER_BEGIN CHK ALTER_END ALTER_BEGIN FK ALTER_END,
      INCLUDE_CONSTRAINT | IS_TRX_TABLE);

  // PRIMARY can be deferred when it is not the AUTO_INCREMENT index. An index
  // on the AUTO_INCREMENT column stays in CREATE TABLE even if that type is
  // deferred or dropped: InnoDB rejects the table otherwise.
  expect_deferred(CREATE_HEAD "  PRIMARY KEY (`a`),\n" KEY_ID ",\n" KEY_B "\n" TABLE_TAIL, DEFER_PRIMARY | DEFER_SECONDARY, DEFER_SECONDARY,
      CREATE_HEAD KEY_ID "\n" TABLE_TAIL "\n",
      ALTER_BEGIN "  PRIMARY KEY (`a`)" ALTER_END,
      "",
      IS_ALTER_TABLE_PRESENT | IS_TRX_TABLE);
  expect_deferred(CREATE_HEAD PK "\n" TABLE_TAIL, DEFER_PRIMARY, 0,
      CREATE_HEAD PK "\n" TABLE_TAIL "\n",
      "",
      "",
      IS_TRX_TABLE);

  // --skip-indexes drops secondary, unique, fulltext and spatial indexes.
  // --skip-constraints drops FOREIGN and CHECK. PRIMARY stays.
  expect_deferred(STMT, DEFER_OBJECTS_DEFAULT, DEFER_INDEX_TYPES | DEFER_CONSTRAINT_TYPES,
      CREATE_HEAD PK "\n" TABLE_TAIL "\n",
      "",
      "",
      IS_TRX_TABLE);

  // Nothing deferred: the statement is rebuilt and no ALTER is produced.
  expect_deferred(CREATE_HEAD PK ",\n" KEY_B "\n" TABLE_TAIL, 0, 0,
      CREATE_HEAD PK ",\n" KEY_B "\n" TABLE_TAIL "\n",
      "",
      "",
      IS_TRX_TABLE);

  // MyISAM is not an optimize-keys engine, so the caller will not defer it.
  expect_deferred("CREATE TABLE `t` (\n  `a` int NOT NULL,\n  KEY `k` (`a`)\n) ENGINE=MyISAM;\n", DEFER_SECONDARY, 0,
      "CREATE TABLE `t` (\n  `a` int NOT NULL\n) ENGINE=MyISAM;\n\n",
      ALTER_BEGIN "  KEY `k` (`a`)" ALTER_END,
      "",
      IS_ALTER_TABLE_PRESENT);

  // --optimize-keys-batchsize splits one type across statements.
  optimize_keys_batchsize = 1;
  expect_deferred(CREATE_HEAD PK ",\n" KEY_B ",\n" KEY_A "\n" TABLE_TAIL, DEFER_SECONDARY, 0,
      CREATE_HEAD PK "\n" TABLE_TAIL "\n",
      ALTER_BEGIN KEY_B ALTER_END ALTER_BEGIN KEY_A ALTER_END,
      "",
      IS_ALTER_TABLE_PRESENT | IS_TRX_TABLE);
  optimize_keys_batchsize = 0;

  // The legacy splitter still groups every secondary index into one ALTER and
  // keeps CHECK constraints inline. mydumper uses that path.
  legacy = g_strdup(CREATE_HEAD PK ",\n" UK ",\n" KEY_B ",\n" CHK ",\n" FK "\n" TABLE_TAIL);
  create_table = g_string_new(NULL);
  alter_table = g_string_new(NULL);
  alter_constraint = g_string_new(NULL);
  flag = global_process_create_table_statement(legacy, create_table, alter_table, alter_constraint, (gchar *)"t", TRUE, TRUE, NULL, NULL);
  g_assert_cmpstr(create_table->str, ==, CREATE_HEAD PK ",\n" CHK "\n" TABLE_TAIL "\n");
  g_assert_cmpstr(alter_table->str, ==, ALTER_BEGIN UK ",\n ADD" KEY_B ALTER_END);
  g_assert_cmpstr(alter_constraint->str, ==, ALTER_BEGIN FK ALTER_END);
  g_assert_cmpint(flag & IS_ALTER_TABLE_PRESENT, !=, 0);
  g_assert_cmpint(flag & INCLUDE_CONSTRAINT, !=, 0);
  g_free(legacy);
  g_string_free(create_table, TRUE);
  g_string_free(alter_table, TRUE);
  g_string_free(alter_constraint, TRUE);
  return 0;
}
