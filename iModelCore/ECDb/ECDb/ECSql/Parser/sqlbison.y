%code top   {
/**************************************************************
 *
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing,
 * software distributed under the License is distributed on an
 * "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
 * KIND, either express or implied.  See the License for the
 * specific language governing permissions and limitations
 * under the License.
 *
 *************************************************************/

//#pragma warning(disable:4603) Give Error on iOS
#include "ECDbPch.h"
#include "SqlTypes.h"
#include <vector>
#include <string.h>

#ifndef _CONNECTIVITY_SQLNODE_HXX
#include "SqlNode.h"
#endif
#ifndef _CONNECTIVITY_SQLPARSE_HXX
#include "SqlParse.h"
#endif
#ifndef _CONNECTIVITY_SQLSCAN_HXX
#include "SqlScan.h"
#endif

#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#endif

#if defined __GNUC__
//    #pragma GCC system_header
#elif defined __SUNPRO_CC
#pragma disable_warn
#elif defined _MSC_VER
#pragma warning(push, 1)
#pragma warning(disable:4273 4701 4706)
#endif

}
%token-table
%{
static Utf8String aEmptyString;

#define CREATE_NODE  context->GetScanner()->NewNode

// yyi is the internal number of the rule being reduced.
// Ueber die Mapping-Tabelle yyrmap wird daraus eine externe Regel-Nr.
#define SQL_NEW_RULE             context->GetScanner()->NewNode(aEmptyString, SQL_NODE_RULE, yyr1[yyn])
#define SQL_NEW_LISTRULE         context->GetScanner()->NewNode(aEmptyString, SQL_NODE_LISTRULE, yyr1[yyn])
#define SQL_NEW_COMMALISTRULE    context->GetScanner()->NewNode(aEmptyString, SQL_NODE_COMMALISTRULE, yyr1[yyn])
#define SQL_NEW_DOTLISTRULE      context->GetScanner()->NewNode(aEmptyString, SQL_NODE_DOTLISTRULE, yyr1[yyn])
// Creates a rule node for the given nonterminal rather than for the one being reduced. Used where a
// construct is spelled out in a helper nonterminal to avoid parser conflicts, but the parse tree must
// look as if the original nonterminal had been reduced (e.g. an explicitly spelled out empty alternative).
#define SQL_NEW_RULE_OF(sym)     context->GetScanner()->NewNode(aEmptyString, SQL_NODE_RULE, YYSYMBOL_##sym)

#if !(defined MACOSX && defined PPC)
#define YYERROR_VERBOSE
#endif

#define SQLyyerror(context, s) \
    {                                 \
    context->error(s);                \
    }

using namespace connectivity;
#define SQLyylex context->SQLlex
%}
    /* symbolic tokens */

%define api.pure full
/* The grammar must stay free of shift/reduce and reduce/reduce conflicts. */
%expect 0
%parse-param { connectivity::OSQLParser* context }
%union {
    connectivity::OSQLParseNode * pParseNode;
}
%type <pParseNode> '(' ')' ',' ':' ';' '?' '[' ']' '{' '}' '.' 'K' 'M' 'G' 'T' 'P'

%token <pParseNode> SQL_TOKEN_ACCESS_DATE SQL_TOKEN_REAL_NUM
%token <pParseNode> SQL_TOKEN_INTNUM SQL_TOKEN_APPROXNUM SQL_TOKEN_NOT SQL_TOKEN_NAME SQL_TOKEN_ARRAY_INDEX


%token <pParseNode> SQL_TOKEN_UMINUS

    /* literal keyword tokens */
%token <pParseNode> SQL_TOKEN_WITH SQL_TOKEN_RECURSIVE

%token <pParseNode> SQL_TOKEN_ALL SQL_TOKEN_ANY SQL_TOKEN_AS SQL_TOKEN_ASC SQL_TOKEN_AVG

%token <pParseNode> SQL_TOKEN_BETWEEN SQL_TOKEN_BY

%token <pParseNode> SQL_TOKEN_NULLS SQL_TOKEN_FIRST SQL_TOKEN_LAST

%token <pParseNode> SQL_TOKEN_CAST SQL_TOKEN_COUNT SQL_TOKEN_CROSS

%token <pParseNode> SQL_TOKEN_DELETE SQL_TOKEN_DESC
%token <pParseNode> SQL_TOKEN_DISTINCT SQL_TOKEN_FORWARD SQL_TOKEN_BACKWARD

%token <pParseNode> SQL_TOKEN_ESCAPE SQL_TOKEN_EXCEPT SQL_TOKEN_EXISTS SQL_TOKEN_FALSE SQL_TOKEN_FROM SQL_TOKEN_FULL

%token <pParseNode> SQL_TOKEN_GROUP SQL_TOKEN_HAVING SQL_TOKEN_IN SQL_TOKEN_INNER SQL_TOKEN_INSERT SQL_TOKEN_INTO SQL_TOKEN_IS SQL_TOKEN_INTERSECT

%token <pParseNode> SQL_TOKEN_JOIN SQL_TOKEN_LIKE SQL_TOKEN_LEFT SQL_TOKEN_RIGHT
%token <pParseNode> SQL_TOKEN_MAX SQL_TOKEN_MIN SQL_TOKEN_NATURAL SQL_TOKEN_NULL SQL_TOKEN_TOTAL

%token <pParseNode> SQL_TOKEN_ON SQL_TOKEN_ORDER SQL_TOKEN_OUTER

%token <pParseNode> SQL_TOKEN_IIF

%token <pParseNode> SQL_TOKEN_SELECT SQL_TOKEN_SET SQL_TOKEN_SOME SQL_TOKEN_SUM

%token <pParseNode> SQL_TOKEN_TRUE SQL_TOKEN_UNION
%token <pParseNode> SQL_TOKEN_UNIQUE SQL_TOKEN_UNKNOWN SQL_TOKEN_UPDATE SQL_TOKEN_USING SQL_TOKEN_VALUE SQL_TOKEN_VALUES
%token <pParseNode> SQL_TOKEN_WHERE
%token <pParseNode> SQL_TOKEN_DOLLAR
%token <pParseNode> SQL_BITWISE_NOT

%token <pParseNode> SQL_TOKEN_NAVIGATION_VALUE

/* time and date functions */
%token <pParseNode> SQL_TOKEN_CURRENT_DATE SQL_TOKEN_CURRENT_TIME SQL_TOKEN_CURRENT_TIMESTAMP

// computational operation
%token <pParseNode> SQL_TOKEN_EVERY

%token <pParseNode> SQL_TOKEN_CASE SQL_TOKEN_THEN SQL_TOKEN_END SQL_TOKEN_WHEN SQL_TOKEN_ELSE

// LIMIT and OFFSET
%token <pParseNode> SQL_TOKEN_LIMIT SQL_TOKEN_OFFSET SQL_TOKEN_ONLY

// PRAGMA ... FOR
%token <pParseNode> SQL_TOKEN_PRAGMA SQL_TOKEN_FOR

//non-standard
%token <pParseNode> SQL_TOKEN_MATCH SQL_TOKEN_ECSQLOPTIONS

//data types (standard and EC)
%token <pParseNode> SQL_TOKEN_INTEGER SQL_TOKEN_INT SQL_TOKEN_INT64 SQL_TOKEN_LONG SQL_TOKEN_BOOLEAN SQL_TOKEN_DOUBLE SQL_TOKEN_REAL SQL_TOKEN_FLOAT
%token <pParseNode> SQL_TOKEN_STRING SQL_TOKEN_VARCHAR SQL_TOKEN_BINARY SQL_TOKEN_BLOB SQL_TOKEN_DATE SQL_TOKEN_TIME SQL_TOKEN_TIMESTAMP

// window functions
%token <pParseNode> SQL_TOKEN_OVER SQL_TOKEN_ROW_NUMBER SQL_TOKEN_NTILE SQL_TOKEN_LEAD SQL_TOKEN_LAG
%token <pParseNode> SQL_TOKEN_FIRST_VALUE SQL_TOKEN_LAST_VALUE SQL_TOKEN_NTH_VALUE
%token <pParseNode> SQL_TOKEN_EXCLUDE SQL_TOKEN_OTHERS SQL_TOKEN_TIES SQL_TOKEN_FOLLOWING SQL_TOKEN_UNBOUNDED SQL_TOKEN_PRECEDING SQL_TOKEN_RANGE SQL_TOKEN_ROWS
%token <pParseNode> SQL_TOKEN_PARTITION SQL_TOKEN_WINDOW SQL_TOKEN_NO SQL_TOKEN_CURRENT SQL_TOKEN_ROW SQL_TOKEN_RANK SQL_TOKEN_DENSE_RANK SQL_TOKEN_PERCENT_RANK SQL_TOKEN_CUME_DIST
%token <pParseNode> SQL_TOKEN_COLLATE SQL_TOKEN_NOCASE SQL_TOKEN_RTRIM SQL_TOKEN_FILTER SQL_TOKEN_GROUPS SQL_TOKEN_GROUP_CONCAT

/* operators
   Operator precedence is encoded in the grammar rules themselves. The precedences below only resolve
   the few remaining shift/reduce conflicts (see the %prec annotations); all of them pick the shift,
   except SQL_CONCAT, which is left-associative. Keep the grammar free of unresolved conflicts. */
%precedence SQL_TOKEN_NAME

%precedence <pParseNode> SQL_TOKEN_OR
%token <pParseNode> SQL_TOKEN_AND

%token <pParseNode> SQL_ARROW

%precedence <pParseNode> SQL_BITWISE_OR
%precedence <pParseNode> SQL_BITWISE_AND

%precedence <pParseNode> SQL_BITWISE_SHIFT_LEFT SQL_BITWISE_SHIFT_RIGHT
%token <pParseNode> SQL_LESSEQ SQL_GREATEQ SQL_NOTEQUAL SQL_LESS SQL_GREAT SQL_EQUAL
%precedence SQL_TOKEN_IS
%precedence SQL_TOKEN_NULL
%precedence <pParseNode> '+'
%token <pParseNode> '-'
%left <pParseNode> SQL_CONCAT
%precedence <pParseNode> '*'
%token <pParseNode> '/' '%'

%token <pParseNode> SQL_DOUBLE_COLON
%precedence SQL_TOKEN_NATURAL SQL_TOKEN_CROSS SQL_TOKEN_FULL SQL_TOKEN_LEFT SQL_TOKEN_RIGHT SQL_TOKEN_INNER SQL_TOKEN_JOIN SQL_TOKEN_ON
%precedence ')'
%precedence '.'

%token <pParseNode> SQL_TOKEN_INVALIDSYMBOL

%type <pParseNode> sql
%type <pParseNode> column_commalist opt_column_array_idx property_path_entry property_path
%type <pParseNode> opt_column_commalist column_ref_commalist opt_column_ref_commalist
%type <pParseNode> opt_order_by_clause ordering_spec_commalist
%type <pParseNode> ordering_spec opt_asc_desc manipulative_statement opt_null_order first_last_desc
%type <pParseNode> delete_statement_searched
%type <pParseNode> type_predicate type_list type_list_item
%type <pParseNode> insert_statement values_or_query_spec values_commalist
%type <pParseNode> opt_all_distinct all_distinct
%type <pParseNode> assignment_commalist assignment
%type <pParseNode> update_statement_searched opt_only_all opt_where_clause
%type <pParseNode> multi_row_values_commalist single_select_statement selection table_exp from_clause table_ref_commalist table_ref
%type <pParseNode> where_clause opt_group_by_clause opt_having_clause
%type <pParseNode> search_condition predicate comparison_predicate comparison_predicate_part_2 between_predicate between_predicate_part_2
%type <pParseNode> like_predicate opt_escape test_for_null null_predicate_part_2 in_predicate in_predicate_part_2 character_like_predicate_part_2 other_like_predicate_part_2
%type <pParseNode> all_or_any_predicate existence_test subquery quantified_comparison_predicate_part_2
%type <pParseNode> scalar_exp_commalist literal
%type <pParseNode> column_ref column parameter range_variable
/* neue Regeln bei OJ */
%type <pParseNode> derived_column as_clause num_primary term num_value_exp term_add_sub
%type <pParseNode> value_exp_primary simple_value_exp_primary unsigned_value_spec cast_spec postfix_cast_spec fct_spec scalar_subquery
%type <pParseNode> general_value_spec iif_spec
%type <pParseNode> aggregate_fct set_fct_type joined_table ecrelationship_join op_relationship_direction
%type <pParseNode> row_value_constructor_commalist row_value_constructor row_value_constructor_elem
%type <pParseNode> qualified_join value_exp join_type outer_join_type join_condition boolean_term
%type <pParseNode> boolean_factor truth_value boolean_test boolean_primary boolean_primary_non_value named_columns_join join_spec
%type <pParseNode> cast_operand cast_target cast_target_primitive_type cast_target_scalar cast_target_array factor datetime_value_exp datetime_term datetime_factor
%type <pParseNode> datetime_primary datetime_value_fct
%type <pParseNode> select_sublist string_value_exp
%type <pParseNode> char_value_exp concatenation char_factor char_primary
%type <pParseNode> value_exp_commalist in_predicate_value unique_test update_source
%type <pParseNode> all sql_not comparison cross_union
%type <pParseNode> select_statement
%type <pParseNode> function_name function_args_commalist function_arg
%type <pParseNode> table_node tablespace_qualified_class_name qualified_class_name class_name table_primary_as_range_column opt_as
%type <pParseNode> table_node_ref table_node_with_opt_member_func_call table_node_path table_node_path_entry opt_member_function_args
%type <pParseNode> case_expression else_clause result_expression result case_specification searched_when_clause simple_when_clause searched_case simple_case
%type <pParseNode> when_operand_list when_operand case_operand opt_extract_value opt_optional_prop
%type <pParseNode> searched_when_clause_list simple_when_clause_list opt_disqualify_primary_join opt_disqualify_polymorphic_constraint
/* window function rules */
%type <pParseNode> window_function window_function_type ntile_function lead_or_lag_function lead_or_lag lead_or_lag_extent rank_function_type
%type <pParseNode> first_or_last_value_function first_or_last_value nth_value_function window_name_or_specification in_line_window_specification opt_lead_or_lag_function
%type <pParseNode> window_name window_definition_list window_definition
%type <pParseNode> new_window_name  window_partition_column_reference_list window_partition_column_reference
%type <pParseNode> window_frame_units window_frame_extent window_frame_start window_frame_preceding window_frame_between window_frame_bound_1 window_frame_bound_2 window_frame_following
%type <pParseNode> opt_window_frame_clause opt_window_partition_clause window_specification opt_window_frame_exclusion opt_window_clause collating_function
%type <pParseNode> opt_collate_clause opt_filter_clause opt_existing_window_name existing_window_name window_frame_bound opt_function_arg
/* LIMIT and OFFSET */
%type <pParseNode> opt_limit_offset_clause limit_offset_clause opt_offset opt_only union_op
/* non-standard */
%type <pParseNode> rtreematch_predicate rtreematch_predicate_part_2
%type <pParseNode> opt_ecsqloptions_clause ecsqloptions_clause ecsqloptions_list ecsqloption ecsqloptionvalue
%type <pParseNode> cte opt_cte_recursive cte_column_list cte_block_body cte_table_name cte_block_list
%type <pParseNode> pragma opt_pragma_set opt_pragma_set_val opt_pragma_func pragma_value pragma_path opt_pragma_for
%type <pParseNode> value_creation_fct
%%

/* Parse Tree an OSQLParser zurueckliefern
 * (der Zugriff ueber yyval nach Aufruf des Parsers scheitert,
 *
 */
sql_single_statement:
        sql         { context->setParseTree( $1 ); }
    |   sql    ';'  { context->setParseTree( $1 ); }
    |   pragma      { context->setParseTree( $1 ); }
    |   pragma ';'  { context->setParseTree( $1 ); }
    ;

sql:
        manipulative_statement
    ;

/* PRAGMA NAME[[= val]|[(val)]] [FOR path]
 */
pragma:
    SQL_TOKEN_PRAGMA SQL_TOKEN_NAME opt_pragma_set opt_pragma_for opt_ecsqloptions_clause
    {
        $$ = SQL_NEW_RULE;
        $$->append($1);
        $$->append($2);
        $$->append($3);
        $$->append($4);
        $$->append($5);
    }
    ;

opt_pragma_for:
    %empty {
        $$ = SQL_NEW_RULE;
    }
    | SQL_TOKEN_FOR pragma_path
    {
        $$ = SQL_NEW_RULE;
        $$->append($2);
    }
    ;

opt_pragma_set:
    %empty {
        $$ = SQL_NEW_RULE;
    }
    | opt_pragma_set_val
    | opt_pragma_func
    ;

opt_pragma_set_val:
    SQL_EQUAL pragma_value
    {
        $$ = SQL_NEW_RULE;
        $$->append($2);
    }
    ;

opt_pragma_func:
    '(' pragma_value ')'
    {
        $$ = SQL_NEW_RULE;
        $$->append($2);
    }
    ;

pragma_value:
        SQL_TOKEN_INTNUM
    |   SQL_TOKEN_APPROXNUM
    |   SQL_TOKEN_NAME
    |   SQL_TOKEN_STRING
    |   SQL_TOKEN_TRUE
    |   SQL_TOKEN_FALSE
    |   SQL_TOKEN_NULL
    ;

pragma_path:
        SQL_TOKEN_NAME
            {
            $$ = SQL_NEW_DOTLISTRULE;
            $$->append($1);
            }
    |   pragma_path '.' SQL_TOKEN_NAME
            {
            $1->append($3);
            $$ = $1;
            }
    |   pragma_path ':' SQL_TOKEN_NAME
            {
            $1->append($3);
            $$ = $1;
            }
    ;

/*
 * CTE query support
 */

opt_cte_recursive:
        %empty {
            $$ = SQL_NEW_RULE;
        }
    | SQL_TOKEN_RECURSIVE
    ;

cte_column_list:
    cte_column_list ',' SQL_TOKEN_NAME
        {
            $1->append($3);
            $$ = $1;
        }
    |   SQL_TOKEN_NAME
        {
            $$ = SQL_NEW_COMMALISTRULE;
            $$->append($1);
        }
    ;

cte_block_body:
        select_statement
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
        }
    |   SQL_TOKEN_VALUES multi_row_values_commalist
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
        }
    ;

cte_table_name:
    SQL_TOKEN_NAME  '(' cte_column_list ')' SQL_TOKEN_AS '(' cte_block_body ')'
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($3);
            $$->append($4 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
            $$->append($5);
            $$->append($6 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($7);
            $$->append($8 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }
    |   SQL_TOKEN_NAME SQL_TOKEN_AS '(' cte_block_body ')'
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($4);
            $$->append($5 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }

cte_block_list:
    cte_block_list ',' cte_table_name
        {
            $1->append($3);
            $$ = $1;
        }
    |
    cte_table_name
        {
            $$ = SQL_NEW_COMMALISTRULE;
            $$->append($1);
        }
    ;

cte:
    SQL_TOKEN_WITH opt_cte_recursive  cte_block_list select_statement
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
        }
    ;


column_commalist:
        column_commalist ',' column
        {
            $1->append($3);
            $$ = $1;
        }
    |   column
        {
            $$ = SQL_NEW_COMMALISTRULE;
            $$->append($1);
        }
    ;

column_ref_commalist:
        column_ref_commalist ',' column_ref
        {
            $1->append($3);
            $$ = $1;
        }
    |   column_ref
        {
            $$ = SQL_NEW_COMMALISTRULE;
            $$->append($1);
        }
    ;

/* TODO: check whether further usages of opt_column_commalist or column_commalist should actually
 be turned into opt_column_ref_commalist or column_ref_commalist respectively. */
opt_column_commalist:
        %empty {$$ = SQL_NEW_RULE;}
    |       '(' column_commalist ')'
            {$$ = SQL_NEW_RULE;
            $$->append($1 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($2);
            $$->append($3 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));}
    ;

opt_column_ref_commalist:
        %empty {$$ = SQL_NEW_RULE;}
    |       '(' column_ref_commalist ')'
            {$$ = SQL_NEW_RULE;
            $$->append($1 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($2);
            $$->append($3 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));}
    ;

    /* module language */

opt_order_by_clause:
        /* empty */
        %empty {$$ = SQL_NEW_RULE;}
    |   SQL_TOKEN_ORDER SQL_TOKEN_BY ordering_spec_commalist
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
        }
    ;

ordering_spec_commalist:
        ordering_spec
        {
            $$ = SQL_NEW_COMMALISTRULE;
            $$->append($1);
        }
    |   ordering_spec_commalist ',' ordering_spec
        {
            $1->append($3);
            $$ = $1;
        }
    ;

ordering_spec:
    predicate opt_asc_desc opt_null_order
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
        }

    |
    row_value_constructor_elem opt_asc_desc opt_null_order
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);

        }
    ;

opt_asc_desc:
        %empty {$$ = SQL_NEW_RULE;}
    |    SQL_TOKEN_ASC
    |    SQL_TOKEN_DESC
    ;

opt_null_order:
        %empty {$$ = SQL_NEW_RULE;}
    |    SQL_TOKEN_NULLS  first_last_desc
         {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
         }
    ;

first_last_desc:
        SQL_TOKEN_FIRST |  SQL_TOKEN_LAST
    ;

sql_not:
    %empty {$$ = SQL_NEW_RULE;}
    |    SQL_TOKEN_NOT
    ;

/* manipulative statements */

manipulative_statement:
            delete_statement_searched
    |       insert_statement
    |       update_statement_searched
    |       select_statement
    |       cte
    ;

select_statement:
        single_select_statement
            {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            }
    |    single_select_statement union_op all select_statement
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
        }
    ;

union_op:
    SQL_TOKEN_INTERSECT
    | SQL_TOKEN_UNION
    | SQL_TOKEN_EXCEPT
    ;


delete_statement_searched:
        SQL_TOKEN_DELETE SQL_TOKEN_FROM opt_only_all table_node opt_where_clause opt_ecsqloptions_clause
            {$$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
            $$->append($5);
            $$->append($6);
            }
    ;


insert_statement:
        SQL_TOKEN_INSERT SQL_TOKEN_INTO table_node opt_column_ref_commalist values_or_query_spec
            {$$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
            $$->append($5);}
        |   SQL_TOKEN_INSERT SQL_TOKEN_INTO SQL_TOKEN_ONLY table_node opt_column_ref_commalist values_or_query_spec
            {$$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
            $$->append($5);
            $$->append($6);}
    ;

values_commalist:
        values_commalist ',' '(' row_value_constructor_commalist ')'
        {
            $$->append($3 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($4);
            $$->append($5 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
            $$ = $1;
        }
    |   '(' row_value_constructor_commalist ')'
        {
            $$ = SQL_NEW_COMMALISTRULE;
            $$->append($1 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($2);
            $$->append($3 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }
    ;

/* Two or more rows. A single-row 'VALUES (...)' is a values_or_query_spec (via select_statement);
   accepting it here as well would make '(VALUES (...))' ambiguous. */
multi_row_values_commalist:
        values_commalist ',' '(' row_value_constructor_commalist ')'
        {
            $1->append($3 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $1->append($4);
            $1->append($5 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
            $$ = $1;
        }
    ;

values_or_query_spec:
        SQL_TOKEN_VALUES '(' row_value_constructor_commalist ')'
        {$$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($3);
            $$->append($4 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }
    ;

row_value_constructor_commalist:
        row_value_constructor
        {
            $$ = SQL_NEW_COMMALISTRULE;
            $$->append($1);
        }
    |   row_value_constructor_commalist ',' row_value_constructor
        {
            $1->append($3);
            $$ = $1;
        }
    ;

row_value_constructor:
            row_value_constructor_elem
    ;
row_value_constructor_elem:
        value_exp
    ;

opt_all_distinct:
            %empty {$$ = SQL_NEW_RULE;}
        |    all_distinct
    ;
all_distinct:
            SQL_TOKEN_ALL
        |    SQL_TOKEN_DISTINCT
    ;
assignment_commalist:
            assignment
            {$$ = SQL_NEW_COMMALISTRULE;
            $$->append($1);}
    |       assignment_commalist ',' assignment
            {$1->append($3);
            $$ = $1;}
    ;

assignment:
        column_ref SQL_EQUAL update_source
            {$$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);}
    ;
update_source:
        value_exp
    ;
update_statement_searched:
        SQL_TOKEN_UPDATE opt_only_all table_node SQL_TOKEN_SET assignment_commalist opt_where_clause opt_ecsqloptions_clause
            {$$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
            $$->append($5);
            $$->append($6);
            $$->append($7);
            }
    ;

opt_where_clause:
        %empty {$$ = SQL_NEW_RULE;}
    |       where_clause
    ;

    /* query expressions */


/* SELECT STATEMENT */
single_select_statement:
        SQL_TOKEN_SELECT opt_all_distinct selection table_exp
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
        }
        | values_or_query_spec
    ;

/* A lone '*' is a scalar_exp_commalist with a single '*' property path (property_path_entry). */
selection:
        scalar_exp_commalist
    ;
opt_limit_offset_clause:
        %empty {$$ = SQL_NEW_RULE;}
    |    limit_offset_clause
    ;
opt_offset:
        %empty {$$ = SQL_NEW_RULE;}
    |    SQL_TOKEN_OFFSET num_value_exp
    {
        $$ = SQL_NEW_RULE;
        $$->append($1);
        $$->append($2);
    }
    ;
limit_offset_clause:
    SQL_TOKEN_LIMIT num_value_exp opt_offset
    {
        $$ = SQL_NEW_RULE;
        $$->append($1);
        $$->append($2);
        $$->append($3);
    }
    ;
table_exp:
        %empty { $$ = SQL_NEW_RULE; }
        | from_clause opt_where_clause opt_group_by_clause opt_having_clause opt_window_clause opt_order_by_clause opt_limit_offset_clause opt_ecsqloptions_clause
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
            $$->append($5);
            $$->append($6);
            $$->append($7);
            $$->append($8);
        }
    ;

from_clause:
        SQL_TOKEN_FROM table_ref_commalist
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
        }
    ;

table_ref_commalist:

        table_ref
            {$$ = SQL_NEW_COMMALISTRULE;
            $$->append($1);}
    |       table_ref_commalist ',' table_ref
            {$1->append($3);
            $$ = $1;}
    ;

opt_as:
        %empty {$$ = SQL_NEW_RULE;}
    |    SQL_TOKEN_AS
    ;

table_primary_as_range_column:
        %empty {
            $$ = SQL_NEW_RULE;
        }
    |   opt_as SQL_TOKEN_NAME opt_column_commalist
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
        }
    ;

opt_only_all:
        %empty {$$ = SQL_NEW_RULE;}
    |    SQL_TOKEN_ONLY
        {
            $$ = SQL_NEW_RULE;
            $$->append($1 = CREATE_NODE("ONLY", SQL_NODE_NAME));
        }
    |    SQL_TOKEN_ALL
        {
            $$ = SQL_NEW_RULE;
            $$->append($1 = CREATE_NODE("ALL", SQL_NODE_NAME));
        }

opt_disqualify_polymorphic_constraint:
        %empty {$$ = SQL_NEW_RULE;}
    |    '+' {
                    $$ = SQL_NEW_RULE;
                    $$->append($1 = CREATE_NODE("+", SQL_NODE_PUNCTUATION));
    }
    ;

/* Never empty: table_ref spells out the 'no ONLY/ALL' alternatives and synthesizes an empty
   opt_only node there, which keeps '+' (polymorphic vs. primary-join disqualifier) LR(1). */
opt_only:
        opt_disqualify_polymorphic_constraint SQL_TOKEN_ONLY {
                    $$ = SQL_NEW_RULE;
                    $$->append($1);
                    $$->append($2 = CREATE_NODE("ONLY", SQL_NODE_NAME));
        }
    |   opt_disqualify_polymorphic_constraint SQL_TOKEN_ALL {
                    $$ = SQL_NEW_RULE;
                    $$->append($1);
                    $$->append($2 = CREATE_NODE("ALL", SQL_NODE_NAME));
        }
    ;

opt_disqualify_primary_join:
        %empty {$$ = SQL_NEW_RULE;}
    |    '+' {
                    $$ = SQL_NEW_RULE;
                    $$->append($1 = CREATE_NODE("+", SQL_NODE_PUNCTUATION));
    }
    ;

table_ref:
        opt_only opt_disqualify_primary_join table_node_with_opt_member_func_call table_primary_as_range_column
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
        }
     |  opt_disqualify_primary_join table_node_with_opt_member_func_call table_primary_as_range_column
        {
            $$ = SQL_NEW_RULE;
            $$->append(SQL_NEW_RULE_OF(opt_only));
            $$->append($1);
            $$->append($2);
            $$->append($3);
        }
    |   opt_only subquery range_variable opt_column_ref_commalist
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
        }
    |   subquery range_variable opt_column_ref_commalist
        {
            $$ = SQL_NEW_RULE;
            $$->append(SQL_NEW_RULE_OF(opt_only));
            $$->append($1);
            $$->append($2);
            $$->append($3);
        }
    |    joined_table
    ;

where_clause:
        SQL_TOKEN_WHERE search_condition
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
        }
    ;

opt_group_by_clause:
        %empty {$$ = SQL_NEW_RULE;}
    |   SQL_TOKEN_GROUP SQL_TOKEN_BY value_exp_commalist
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
        }
    ;

opt_having_clause:
        %empty {$$ = SQL_NEW_RULE;}
    |       SQL_TOKEN_HAVING search_condition
            {$$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);}
    ;

    /* search conditions */
/* NULL, TRUE and FALSE are value expressions (general_value_spec) and thus covered by the
   'X IS [NOT] <value_exp>' alternative of boolean_test, which builds the same node. */
truth_value:
        SQL_TOKEN_UNKNOWN
      | type_predicate
      ;
boolean_primary:
        boolean_primary_non_value
      | value_exp %prec SQL_TOKEN_OR /* in '(' value_exp ')' prefer the parenthesized value_exp */
    ;
boolean_primary_non_value:
        predicate
      | '(' search_condition ')'
        {
            $$ = SQL_NEW_RULE_OF(boolean_primary);
            $$->append($1 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($2);
            $$->append($3 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }
    ;

/* The left-hand side of 'X IS ...' in boolean_test is either a predicate, a parenthesized search
   condition, or a simple operand (literal, parameter, function call, property, scalar subquery).
   Any other value expression followed by IS is parsed as comparison_predicate (or test_for_null),
   using the IS alternative of 'comparison'. */
boolean_test:
        boolean_primary
        /* X IS [NOT] UNKNOWN, and the X IS [NOT] (ClassName) type predicate. */
    |   boolean_primary_non_value SQL_TOKEN_IS sql_not truth_value
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
        }
    |   simple_value_exp_primary SQL_TOKEN_IS sql_not truth_value
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
        }
        /* X IS [NOT] <value_exp>: SQLite null-safe comparison between two operands.
           Any value expression is allowed on the right-hand side, including NULL/TRUE/FALSE. */
    |   boolean_primary_non_value SQL_TOKEN_IS sql_not value_exp
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
        }
    |   simple_value_exp_primary SQL_TOKEN_IS sql_not value_exp
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
        }
    ;
boolean_factor:
        boolean_test
    |   SQL_TOKEN_NOT boolean_test
        { // boolean_factor: rule 1
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
        }
    ;
boolean_term:
        boolean_factor
    |    boolean_term SQL_TOKEN_AND boolean_factor
        {
            $$ = SQL_NEW_RULE; // boolean_term: rule 1
            $$->append($1);
            $$->append($2);
            $$->append($3);
        }
    ;
search_condition:
        boolean_term
    |    search_condition SQL_TOKEN_OR boolean_term
        {
            $$ = SQL_NEW_RULE; // search_condition
            $$->append($1);
            $$->append($2);
            $$->append($3);
        }
    ;

type_predicate:
        '(' type_list ')'
        {
        $$ = SQL_NEW_RULE;
        $$->append($1 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
        $$->append($2);
        $$->append($3 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }
        ;
type_list:
        type_list_item
        {
        $$ = SQL_NEW_COMMALISTRULE;
        $$->append($1);
        }
    |   type_list ',' type_list_item
        {
        $1->append($3);
        $$ = $1;
        }
    ;

/* 'opt_only' is inlined here (rather than 'opt_only table_node') so that the type predicate
   stays reachable: without it, the empty 'opt_only' reduction loses a shift/reduce race
   against value_exp's property_path in the 'X IS (...)' context.
   A type predicate is reached only for a *qualified* class name (schema.Class), an ONLY/ALL
   prefix, or a comma-separated list. A single *unqualified* name in parentheses - e.g.
   'X IS (S2)' - still reduces as a parenthesized value_exp (null-safe comparison), not a
   type predicate; so if an identifier is both a class and a property name, the value-
   expression (property) reading wins.
   A *qualified* name in parentheses - e.g. 'X IS (alias.prop)' - does reduce here as a type
   predicate, but the semantic layer (ECSqlParser::TryParseParenthesizedNameAsValueExp)
   reinterprets it as a property reference (null-safe comparison) when the name does not resolve
   to a class. See ECSqlStatementTests IsAndIsNotOperatorNullSafeSemantics. */
type_list_item:
    table_node
    {
    $$ = SQL_NEW_RULE;
    $$->append(CREATE_NODE("", SQL_NODE_RULE, OSQLParser::RuleID(OSQLParseNode::opt_only)));
    $$->append($1);
    }
    |   opt_disqualify_polymorphic_constraint SQL_TOKEN_ONLY table_node
    {
    $$ = SQL_NEW_RULE;
    OSQLParseNode* pOptOnly = CREATE_NODE("", SQL_NODE_RULE, OSQLParser::RuleID(OSQLParseNode::opt_only));
    pOptOnly->append($1);
    pOptOnly->append($2 = CREATE_NODE("ONLY", SQL_NODE_NAME));
    $$->append(pOptOnly);
    $$->append($3);
    }
    |   opt_disqualify_polymorphic_constraint SQL_TOKEN_ALL table_node
    {
    $$ = SQL_NEW_RULE;
    OSQLParseNode* pOptOnly = CREATE_NODE("", SQL_NODE_RULE, OSQLParser::RuleID(OSQLParseNode::opt_only));
    pOptOnly->append($1);
    pOptOnly->append($2 = CREATE_NODE("ALL", SQL_NODE_NAME));
    $$->append(pOptOnly);
    $$->append($3);
    }
    ;

predicate:
        comparison_predicate
    |   between_predicate
    |   all_or_any_predicate
    |   existence_test
    |   unique_test
    |   test_for_null
    |   in_predicate
    |   like_predicate
    |   rtreematch_predicate
    ;



comparison_predicate_part_2:
        comparison row_value_constructor
        {
            $$ = SQL_NEW_RULE; // comparison_predicate: rule 1
            $$->append($1);
            $$->append($2);
        }
comparison_predicate:
        row_value_constructor comparison row_value_constructor
        {
            $$ = SQL_NEW_RULE; // comparison_predicate: rule 1
            $$->append($1);
            $$->append($2);
            $$->append($3);
        }
    ;
comparison:
        SQL_LESS
      | SQL_NOTEQUAL
      | SQL_EQUAL
      | SQL_GREAT
      | SQL_LESSEQ
      | SQL_GREATEQ
      | SQL_TOKEN_IS sql_not %prec SQL_TOKEN_IS /* 'IS [NOT] NULL' is a null_predicate, see SQL_TOKEN_NULL precedence */
        {
          $$ = SQL_NEW_RULE;
          $$->append($1);
          $$->append($2);
        }
    ;
between_predicate_part_2:
    sql_not SQL_TOKEN_BETWEEN row_value_constructor SQL_TOKEN_AND row_value_constructor
        {
            $$ = SQL_NEW_RULE; // between_predicate: rule 1
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
            $$->append($5);
        }
between_predicate:
        row_value_constructor between_predicate_part_2
        {
            $$ = SQL_NEW_RULE; // between_predicate: rule 1
            $$->append($1);
            $$->append($2);
        }
    ;
character_like_predicate_part_2:
    sql_not SQL_TOKEN_LIKE string_value_exp opt_escape
        {
            $$ = SQL_NEW_RULE; // like_predicate: rule 1
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
        }
    ;
other_like_predicate_part_2:
    sql_not SQL_TOKEN_LIKE num_primary opt_escape
        {
            $$ = SQL_NEW_RULE; // like_predicate: rule 1
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
        }
    ;
like_predicate:
        row_value_constructor character_like_predicate_part_2
        {
            $$ = SQL_NEW_RULE; // like_predicate: rule 1
            $$->append($1);
            $$->append($2);
        }
    |    row_value_constructor other_like_predicate_part_2
        {
            $$ = SQL_NEW_RULE;  // like_predicate: rule 3
            $$->append($1);
            $$->append($2);
        }
    ;

opt_escape:
        %empty {$$ = SQL_NEW_RULE;}
    |   SQL_TOKEN_ESCAPE string_value_exp
            {$$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);}
    ;

null_predicate_part_2:
    SQL_TOKEN_IS sql_not SQL_TOKEN_NULL
    {
        $$ = SQL_NEW_RULE; // test_for_null: rule 1
        $$->append($1);
        $$->append($2);
        $$->append($3);
    }
    ;
test_for_null:
        row_value_constructor null_predicate_part_2
        {
            $$ = SQL_NEW_RULE; // test_for_null: rule 1
            $$->append($1);
            $$->append($2);
        }
    ;
in_predicate_value:
        subquery
        {$$ = SQL_NEW_RULE;
            $$->append($1);
        }
      | '(' value_exp_commalist ')'
        {$$ = SQL_NEW_RULE;
            $$->append($1 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($2);
            $$->append($3 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }
    ;
in_predicate_part_2:
    sql_not SQL_TOKEN_IN in_predicate_value
    {
        $$ = SQL_NEW_RULE;// in_predicate: rule 1
        $$->append($1);
        $$->append($2);
        $$->append($3);
    }
    ;
in_predicate:
        row_value_constructor in_predicate_part_2
        {
            $$ = SQL_NEW_RULE;// in_predicate: rule 1
            $$->append($1);
            $$->append($2);
        }
    ;
/* ANY/SOME are spelled out (instead of an any_all_some nonterminal) so that after a comparison
   operator 'ANY (' / 'SOME (' can be followed either by a subquery or by the aggregate's argument
   without a premature reduction; the token after '(' decides. */
quantified_comparison_predicate_part_2:
        comparison SQL_TOKEN_ALL subquery
    {
        $$ = SQL_NEW_RULE;
        $$->append($1);
        $$->append($2);
        $$->append($3);
    }
    |   comparison SQL_TOKEN_ANY subquery
    {
        $$ = SQL_NEW_RULE;
        $$->append($1);
        $$->append($2);
        $$->append($3);
    }
    |   comparison SQL_TOKEN_SOME subquery
    {
        $$ = SQL_NEW_RULE;
        $$->append($1);
        $$->append($2);
        $$->append($3);
    }
    ;
all_or_any_predicate:
        row_value_constructor quantified_comparison_predicate_part_2
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
        }
    ;

rtreematch_predicate:
       row_value_constructor rtreematch_predicate_part_2
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
        }
    ;

rtreematch_predicate_part_2:
       sql_not SQL_TOKEN_MATCH fct_spec
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
        }
    ;

existence_test:
        SQL_TOKEN_EXISTS subquery
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
        }
    ;
unique_test:
        SQL_TOKEN_UNIQUE subquery
        {$$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);}
    ;
subquery:
        '(' SQL_TOKEN_VALUES multi_row_values_commalist ')'
        {
            $$ = SQL_NEW_RULE;
            $$->append($1 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($2);
            $$->append($3);
            $$->append($4 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }
    |   '(' select_statement ')'
        {
            $$ = SQL_NEW_RULE;
            $$->append($1 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($2);
            $$->append($3 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }
    |   '(' cte ')'
        {
            $$ = SQL_NEW_RULE;
            $$->append($1 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($2);
            $$->append($3 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }
    ;

    /* scalar expressions */
scalar_exp_commalist:
        select_sublist
        {
            $$ = SQL_NEW_COMMALISTRULE;
            $$->append($1);
        }
    |   scalar_exp_commalist ',' select_sublist
        {
            $1->append($3);
            $$ = $1;
        }
    ;
select_sublist:
    derived_column
    ;

literal:
        SQL_TOKEN_INT
    |   SQL_TOKEN_REAL_NUM
    |   SQL_TOKEN_INTNUM
    |   SQL_TOKEN_APPROXNUM
    |   SQL_TOKEN_ACCESS_DATE
    ;

    /* miscellaneous */
as_clause:
        %empty {$$ = SQL_NEW_RULE;}
    |    SQL_TOKEN_AS column
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
        }
    |    column
    ;

unsigned_value_spec:
        general_value_spec
    |    literal
    ;
general_value_spec:
        parameter
    | SQL_TOKEN_NULL
    | SQL_TOKEN_FALSE
    | SQL_TOKEN_TRUE
    ;
iif_spec:
    SQL_TOKEN_IIF '(' search_condition ',' result ',' result  ')'
        {
        $$ = SQL_NEW_RULE;
        $$->append($1);
        $$->append($3);
        $$->append($5);
        $$->append($7);


        }

fct_spec:
        aggregate_fct
    |   iif_spec
    |   value_creation_fct
    |   function_name '(' ')'
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($3 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }
    |   function_name '(' function_args_commalist ')'
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($3);
            $$->append($4 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }
    |   function_name '(' all_distinct function_arg ')'
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($3);
            $$->append($4);
            $$->append($5 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }
    ;

function_name:
        SQL_TOKEN_NAME
    |   SQL_TOKEN_RTRIM
    ;

value_creation_fct:
        SQL_TOKEN_NAVIGATION_VALUE '(' derived_column ',' function_arg opt_function_arg ')'
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($3);
            $$->append($4 = CREATE_NODE(",", SQL_NODE_PUNCTUATION));
            $$->append($5);
            $$->append($6);
            $$->append($7 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }
        ;

aggregate_fct:
        SQL_TOKEN_MAX '(' opt_all_distinct  function_args_commalist ')'
        {
            if($4->count() != 1)
                {
                SQLyyerror(context, "Use GREATEST(arg0, arg1 [, ...]) instead of MAX(arg0, arg1 [, ...])");
                YYERROR;
                }

            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($3);
            $$->append($4 = $4->getChild(0));
            $$->append($5 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));

        }
    |   SQL_TOKEN_MIN '(' opt_all_distinct  function_args_commalist ')'
        {
            if($4->count() != 1)
                {
                SQLyyerror(context, "Use LEAST(arg0, arg1 [, ...]) instead of MIN(arg0, arg1 [, ...])");
                YYERROR;
                }

            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($3);
            $$->append($4 = $4->getChild(0));
            $$->append($5 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));

        }
    |   set_fct_type '(' opt_all_distinct function_arg ')'
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($3);
            $$->append($4);
            $$->append($5 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }
    |   SQL_TOKEN_ANY '(' opt_all_distinct function_arg ')'
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($3);
            $$->append($4);
            $$->append($5 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }
    |   SQL_TOKEN_SOME '(' opt_all_distinct function_arg ')'
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($3);
            $$->append($4);
            $$->append($5 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }
    |   SQL_TOKEN_COUNT '(' '*' ')'
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($3 = CREATE_NODE("*", SQL_NODE_PUNCTUATION));
            $$->append($4 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }
    |   SQL_TOKEN_COUNT '(' function_arg ')'
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append(SQL_NEW_RULE_OF(opt_all_distinct));
            $$->append($3);
            $$->append($4 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }
    |   SQL_TOKEN_COUNT '(' all_distinct function_arg ')'
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($3);
            $$->append($4);
            $$->append($5 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }
    |   SQL_TOKEN_GROUP_CONCAT '(' opt_all_distinct function_arg opt_function_arg ')'
        {
            if ($3->isToken() && $5->count()!=0)
                {
                SQLyyerror(context, "Aggregate function can use DISTINCT or ALL keywords only with one argument.");
                YYERROR;
                }
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($3);
            $$->append($4);
            $$->append($5);
            $$->append($6 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }
    ;

opt_function_arg:
        %empty {$$ = SQL_NEW_RULE;}
    |   ',' function_arg
    {
        $$ = SQL_NEW_RULE;
        $$->append($1 = CREATE_NODE(",", SQL_NODE_PUNCTUATION));
        $$->append($2);
    }
    ;

set_fct_type:
        SQL_TOKEN_AVG
    |   SQL_TOKEN_SUM
    |   SQL_TOKEN_EVERY
    |   SQL_TOKEN_TOTAL
    ;

outer_join_type:
        SQL_TOKEN_LEFT
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
        }
      | SQL_TOKEN_RIGHT
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
        }
      | SQL_TOKEN_FULL
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
        }
      ;
join_condition:
        SQL_TOKEN_ON search_condition
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
        }
        ;
join_spec:
        join_condition
      | named_columns_join
      ;
/* Never empty: qualified_join spells out the bare 'JOIN' alternatives and synthesizes an empty
   join_type node there. */
join_type:
        SQL_TOKEN_INNER
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
        }
      | outer_join_type
      | outer_join_type SQL_TOKEN_OUTER
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
        }
    ;
/* Join rules that can end right before another join keyword or ON carry the lowest precedence, so
   such a token is shifted: a join chain nests to the right, and ON binds to the nearest join. */
cross_union:
        table_ref SQL_TOKEN_CROSS SQL_TOKEN_JOIN table_ref %prec SQL_TOKEN_NAME
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
        }
    |   table_ref SQL_TOKEN_CROSS SQL_TOKEN_JOIN table_ref join_condition
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
            $$->append($5);
        }
    ;

qualified_join:
        /* if SQL_TOKEN_NATURAL, then no join_spec */
        table_ref SQL_TOKEN_NATURAL join_type SQL_TOKEN_JOIN table_ref %prec SQL_TOKEN_NAME
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
            $$->append($5);
        }
    |    table_ref SQL_TOKEN_NATURAL SQL_TOKEN_JOIN table_ref %prec SQL_TOKEN_NAME
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append(SQL_NEW_RULE_OF(join_type));
            $$->append($3);
            $$->append($4);
        }
    |    table_ref join_type SQL_TOKEN_JOIN table_ref join_spec
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
            $$->append($5);
        }
    |    table_ref SQL_TOKEN_JOIN table_ref join_spec
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append(SQL_NEW_RULE_OF(join_type));
            $$->append($2);
            $$->append($3);
            $$->append($4);
        }
    |    cross_union
    ;

window_function:
	window_function_type opt_filter_clause SQL_TOKEN_OVER window_name_or_specification
	{
			$$ = SQL_NEW_RULE;
			$$->append($1);
			$$->append($2);
			$$->append($3);
            $$->append($4);
	}
	;

window_function_type:
		rank_function_type '(' ')'
		{
			$$ = SQL_NEW_RULE;
			$$->append($1);
			$$->append($2 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
			$$->append($3 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
		}
	|	SQL_TOKEN_ROW_NUMBER '(' ')'
		{
			$$ = SQL_NEW_RULE;
			$$->append($1);
			$$->append($2 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
			$$->append($3 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
		}
	| aggregate_fct
	| ntile_function
	| lead_or_lag_function
	| first_or_last_value_function
	| nth_value_function
    ;

ntile_function :
	SQL_TOKEN_NTILE '(' function_arg ')'
	{
			$$ = SQL_NEW_RULE;
			$$->append($1);
			$$->append($2 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
			$$->append($3);
			$$->append($4 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
	}
	;

opt_lead_or_lag_function:
	%empty {$$ = SQL_NEW_RULE;}
	| ',' function_arg
		{
			$$ = SQL_NEW_RULE;
			$$->append($1 = CREATE_NODE(",", SQL_NODE_PUNCTUATION));
			$$->append($2);
		}
	| ',' function_arg ',' function_arg
		{
			$$ = SQL_NEW_RULE;
			$$->append($1 = CREATE_NODE(",", SQL_NODE_PUNCTUATION));
			$$->append($2);
			$$->append($3 = CREATE_NODE(",", SQL_NODE_PUNCTUATION));
			$$->append($4);
		}
	;

lead_or_lag_function:
	lead_or_lag '(' lead_or_lag_extent opt_lead_or_lag_function ')'
	{
			$$ = SQL_NEW_RULE;
			$$->append($1);
			$$->append($2 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
			$$->append($3);
			$$->append($4);
			$$->append($5 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
	}
	;

lead_or_lag:
		SQL_TOKEN_LEAD
	|	SQL_TOKEN_LAG
	;

lead_or_lag_extent:
	function_arg
	;


first_or_last_value_function:
	first_or_last_value '(' function_arg ')'
	{
			$$ = SQL_NEW_RULE;
			$$->append($1);
			$$->append($2 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
			$$->append($3);
			$$->append($4 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
	}
	;

first_or_last_value :
		SQL_TOKEN_FIRST_VALUE
	|	SQL_TOKEN_LAST_VALUE
	;

nth_value_function:
	SQL_TOKEN_NTH_VALUE '(' function_arg ',' function_arg ')'
	{
			$$ = SQL_NEW_RULE;
			$$->append($1);
			$$->append($2 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
			$$->append($3);
			$$->append($4 = CREATE_NODE(",", SQL_NODE_PUNCTUATION));
			$$->append($5);
			$$->append($6 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
	}
	;

opt_filter_clause:
       /* empty */
        %empty {$$ = SQL_NEW_RULE;}
    |   SQL_TOKEN_FILTER '(' where_clause ')'
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($3);
            $$->append($4 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }

window_name:
	SQL_TOKEN_NAME
	;

window_name_or_specification:
		window_name
	|	in_line_window_specification
	;

in_line_window_specification:
	window_specification
	;

opt_window_clause:
		/* empty */
        %empty {$$ = SQL_NEW_RULE;}
	|	SQL_TOKEN_WINDOW window_definition_list
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
        }
	;

window_definition_list:
		window_definition_list ',' window_definition
			{$1->append($3);
			$$ = $1;}
	|	window_definition
			{$$ = SQL_NEW_COMMALISTRULE;
			$$->append($1);}
	;

window_definition:
	new_window_name SQL_TOKEN_AS window_specification
	{
		$$ = SQL_NEW_RULE;
		$$->append($1);
		$$->append($2);
		$$->append($3);
	}
	;

new_window_name:
	window_name
	;

window_specification:
	'('
        opt_existing_window_name
		opt_window_partition_clause
		opt_order_by_clause
		opt_window_frame_clause
	')'
	{
		$$ = SQL_NEW_RULE;
		$$->append($1 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
		$$->append($2);
		$$->append($3);
		$$->append($4);
        $$->append($5);
		$$->append($6 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
	}
	;

opt_existing_window_name:
		%empty {$$ = SQL_NEW_RULE;}
	|	existing_window_name
	;

existing_window_name:
	window_name
	;

opt_window_partition_clause:
	    /* empty */
        %empty {$$ = SQL_NEW_RULE;}
	|	SQL_TOKEN_PARTITION SQL_TOKEN_BY window_partition_column_reference_list
	    {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
	    }
	;

opt_window_frame_clause:
	    /* empty */
        %empty {$$ = SQL_NEW_RULE;}
	|	window_frame_units window_frame_extent opt_window_frame_exclusion
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
        }
	;

window_partition_column_reference_list:
	window_partition_column_reference_list ',' window_partition_column_reference
			{$1->append($3);
			$$ = $1;}
	|	window_partition_column_reference
			{$$ = SQL_NEW_COMMALISTRULE;
			$$->append($1);}
	;

window_partition_column_reference:
	column_ref opt_collate_clause
	{
		$$ = SQL_NEW_RULE;
		$$->append($1);
		$$->append($2);
	}
	;

opt_window_frame_exclusion:
	    /* empty */
        %empty {$$ = SQL_NEW_RULE;}
	|	SQL_TOKEN_EXCLUDE SQL_TOKEN_CURRENT SQL_TOKEN_ROW
		{
			$$ = SQL_NEW_RULE;
			$$->append($1);
			$$->append($2);
			$$->append($3);
		}
	|	SQL_TOKEN_EXCLUDE SQL_TOKEN_GROUP
		{
			$$ = SQL_NEW_RULE;
			$$->append($1);
			$$->append($2);
		}
	|	SQL_TOKEN_EXCLUDE SQL_TOKEN_TIES
		{
			$$ = SQL_NEW_RULE;
			$$->append($1);
			$$->append($2);
		}
	|	SQL_TOKEN_EXCLUDE SQL_TOKEN_NO SQL_TOKEN_OTHERS
		{
			$$ = SQL_NEW_RULE;
			$$->append($1);
			$$->append($2);
			$$->append($3);
		}
	;
	;

window_frame_units:
		SQL_TOKEN_ROWS
	|	SQL_TOKEN_RANGE
    |   SQL_TOKEN_GROUPS
	;

window_frame_extent:
		window_frame_start
	|	window_frame_between
	;

window_frame_start:
		SQL_TOKEN_UNBOUNDED SQL_TOKEN_PRECEDING
		{
			$$ = SQL_NEW_RULE;
			$$->append($1);
			$$->append($2);
		}
	|	value_exp SQL_TOKEN_PRECEDING
	    {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
	    }
	;
	|	SQL_TOKEN_CURRENT SQL_TOKEN_ROW
		{
			$$ = SQL_NEW_RULE;
			$$->append($1);
			$$->append($2);
		}
	;

window_frame_preceding:
	value_exp SQL_TOKEN_PRECEDING
	{
		$$ = SQL_NEW_RULE;
		$$->append($1);
		$$->append($2);
	}
	;

window_frame_between:
	SQL_TOKEN_BETWEEN window_frame_bound_1 SQL_TOKEN_AND window_frame_bound_2
	{
		$$ = SQL_NEW_RULE;
		$$->append($1);
		$$->append($2);
		$$->append($3);
		$$->append($4);
	}
	;

window_frame_bound:
        window_frame_preceding
    |   SQL_TOKEN_CURRENT SQL_TOKEN_ROW
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
        }
    |   window_frame_following
    ;

window_frame_bound_1:
        window_frame_bound
    |   SQL_TOKEN_UNBOUNDED SQL_TOKEN_PRECEDING
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
        }
	;

window_frame_bound_2:
        window_frame_bound
    |   SQL_TOKEN_UNBOUNDED SQL_TOKEN_FOLLOWING
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
        }
    ;

window_frame_following:
	value_exp SQL_TOKEN_FOLLOWING
	{
		$$ = SQL_NEW_RULE;
		$$->append($1);
		$$->append($2);
	}
	;

rank_function_type:
		SQL_TOKEN_RANK
	|	SQL_TOKEN_DENSE_RANK
	|	SQL_TOKEN_PERCENT_RANK
	|	SQL_TOKEN_CUME_DIST
	;

opt_collate_clause:
        /* empty */
	    %empty {$$ = SQL_NEW_RULE;}
	|   SQL_TOKEN_COLLATE collating_function
		{
			$$ = SQL_NEW_RULE;
			$$->append($1);
			$$->append($2);
		}
	;

collating_function:
        SQL_TOKEN_BINARY
    |   SQL_TOKEN_NOCASE
    |   SQL_TOKEN_RTRIM

/*ECSQL extension*/
ecrelationship_join:
        table_ref join_type SQL_TOKEN_JOIN table_ref SQL_TOKEN_USING table_node_ref op_relationship_direction
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
            $$->append($5);
            $$->append($6);
            $$->append($7);
        }
    |   table_ref SQL_TOKEN_JOIN table_ref SQL_TOKEN_USING table_node_ref op_relationship_direction
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append(SQL_NEW_RULE_OF(join_type));
            $$->append($2);
            $$->append($3);
            $$->append($4);
            $$->append($5);
            $$->append($6);
        }
    ;

op_relationship_direction:
        %empty {$$ = SQL_NEW_RULE;}
    |    SQL_TOKEN_FORWARD
    |    SQL_TOKEN_BACKWARD
    ;
joined_table:
        ecrelationship_join
    |    qualified_join
    ;
named_columns_join:
        SQL_TOKEN_USING '(' column_commalist ')'
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($3);
            $$->append($4 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }
    ;


all:
    %empty {$$ = SQL_NEW_RULE;}
    |    SQL_TOKEN_ALL

    ;
scalar_subquery:
        subquery
    ;
cast_operand:
        value_exp
    ;

cast_target_primitive_type:
      SQL_TOKEN_BINARY
    | SQL_TOKEN_BLOB
    | SQL_TOKEN_BOOLEAN
    | SQL_TOKEN_DOUBLE
    | SQL_TOKEN_FLOAT
    | SQL_TOKEN_INT
    | SQL_TOKEN_INTEGER
    | SQL_TOKEN_INT64
    | SQL_TOKEN_LONG
    | SQL_TOKEN_REAL
    | SQL_TOKEN_STRING
    | SQL_TOKEN_DATE
    | SQL_TOKEN_TIME
    | SQL_TOKEN_TIMESTAMP
    | SQL_TOKEN_VARCHAR
    | SQL_TOKEN_NAME
    ;

cast_target_scalar:
    cast_target_primitive_type
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
        }
    | SQL_TOKEN_NAME '.' SQL_TOKEN_NAME
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE(".", SQL_NODE_PUNCTUATION));
            $$->append($3);
        }
        ;

cast_target_array:
    cast_target_scalar SQL_TOKEN_ARRAY_INDEX
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
        }
        ;

cast_target:
    cast_target_scalar
    | cast_target_array
        ;

cast_spec:
      SQL_TOKEN_CAST '(' cast_operand SQL_TOKEN_AS cast_target ')'
      {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($3);
            $$->append($4);
            $$->append($5);
            $$->append($6 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }
    ;
opt_optional_prop:
    %empty {$$ = SQL_NEW_RULE;}
    |    '?' {
        $$ = SQL_NEW_RULE;
        $$->append($1 = CREATE_NODE("?", SQL_NODE_PUNCTUATION));
    }

    ;
opt_extract_value:
      %empty { $$ = SQL_NEW_RULE; }
    | SQL_ARROW  property_path opt_optional_prop
        {
           $$ = SQL_NEW_RULE;
           $$->append($2);
           $$->append($3);
        }
        ;
simple_value_exp_primary:
        unsigned_value_spec
      | fct_spec
      | column_ref
      | scalar_subquery
      | '(' value_exp ')'
        {
            $$ = SQL_NEW_RULE_OF(value_exp_primary);
            $$->append($1 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($2);
            $$->append($3 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
        }
    ;
value_exp_primary:
        simple_value_exp_primary %prec SQL_TOKEN_OR /* prefer shifting IS in boolean_test */
      | case_expression
      | window_function
      | cast_spec
    ;

num_primary:
        value_exp_primary
    |   postfix_cast_spec
    ;

postfix_cast_spec:
        num_primary SQL_DOUBLE_COLON cast_target
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
        }
    |   char_primary SQL_DOUBLE_COLON cast_target
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
        }
    |   datetime_primary SQL_DOUBLE_COLON cast_target
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
        }
    ;

factor:
        num_primary
    |    '-' num_primary
        {
            $$ = SQL_NEW_RULE;
            $$->append($1 = CREATE_NODE("-", SQL_NODE_PUNCTUATION));
            $$->append($2);
        }
    |    '+' num_primary
        {
            $$ = SQL_NEW_RULE;
            $$->append($1 = CREATE_NODE("+", SQL_NODE_PUNCTUATION));
            $$->append($2);
        }
    |    SQL_BITWISE_NOT num_primary
        {
            $$ = SQL_NEW_RULE;
            $$->append($1 = CREATE_NODE("~", SQL_NODE_PUNCTUATION));
            $$->append($2);
        }
    ;

term:
        factor
      | term '*' factor
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("*", SQL_NODE_PUNCTUATION));
            $$->append($3);
        }
      | term '/' factor
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("/", SQL_NODE_PUNCTUATION));
            $$->append($3);
        }
      | term '%' factor
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("%", SQL_NODE_PUNCTUATION));
            $$->append($3);
        }
      ;

term_add_sub:
        term
      | term_add_sub '+' term
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("+", SQL_NODE_PUNCTUATION));
            $$->append($3);
        }
      | term_add_sub '-' term
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("-", SQL_NODE_PUNCTUATION));
            $$->append($3);
        }
      ;

num_value_exp:
        term_add_sub %prec SQL_BITWISE_SHIFT_LEFT /* prefer shifting a following '+' */
      | num_value_exp SQL_BITWISE_SHIFT_LEFT term_add_sub
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("<<", SQL_NODE_PUNCTUATION));
            $$->append($3);
        }
      | num_value_exp SQL_BITWISE_SHIFT_RIGHT term_add_sub
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE(">>", SQL_NODE_PUNCTUATION));
            $$->append($3);
        }
      | num_value_exp SQL_BITWISE_OR term_add_sub
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("|", SQL_NODE_PUNCTUATION));
            $$->append($3);
        }
      | num_value_exp SQL_BITWISE_AND term_add_sub
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("&", SQL_NODE_PUNCTUATION));
            $$->append($3);
        }
      ;

datetime_primary:
     datetime_value_fct
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
        }
    ;
datetime_value_fct:
        SQL_TOKEN_CURRENT_DATE
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
        }
      | SQL_TOKEN_CURRENT_TIMESTAMP
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
        }
      | SQL_TOKEN_CURRENT_TIME
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
        }
      | SQL_TOKEN_DATE SQL_TOKEN_STRING
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
        }
      | SQL_TOKEN_TIMESTAMP SQL_TOKEN_STRING
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
        }
      | SQL_TOKEN_TIME SQL_TOKEN_STRING
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
        }
    ;

datetime_factor:
        datetime_primary
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
        }
    ;
datetime_term:
        datetime_factor
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
        }
    ;

datetime_value_exp:
        datetime_term
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
        }
  ;

value_exp_commalist:
        value_exp
            {$$ = SQL_NEW_COMMALISTRULE;
            $$->append($1);}
    |   value_exp_commalist ',' value_exp
            {$1->append($3);
            $$ = $1;}
    ;

function_arg:
        result
    ;

function_args_commalist:
        function_arg
            {
            $$ = SQL_NEW_COMMALISTRULE;
            $$->append($1);
            }
    |   function_args_commalist ',' function_arg
            {
            $1->append($3);
            $$ = $1;
            }
    ;

value_exp:
        num_value_exp
      | string_value_exp
      | datetime_value_exp
    ;

string_value_exp:
        char_value_exp %prec SQL_BITWISE_SHIFT_LEFT /* prefer shifting a following '+' */
    ;

char_value_exp:
        char_factor
    |    concatenation
    ;
concatenation:
        char_value_exp '+' char_factor
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE("+", SQL_NODE_PUNCTUATION));
            $$->append($3);
        }
    |    value_exp SQL_CONCAT value_exp
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
        }
    ;

char_primary:
            SQL_TOKEN_STRING
    ;
char_factor:
        char_primary
    ;

derived_column:
        value_exp as_clause
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
        }
    ;


table_node:
    qualified_class_name
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
        }
    |   tablespace_qualified_class_name
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
        };

tablespace_qualified_class_name:
        SQL_TOKEN_NAME '.' qualified_class_name
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE(".", SQL_NODE_PUNCTUATION));
            $$->append($3);
        };

qualified_class_name:
        SQL_TOKEN_NAME '.' class_name
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE(".", SQL_NODE_PUNCTUATION));
            $$->append($3);
        }
        |
        SQL_TOKEN_NAME ':' class_name
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2 = CREATE_NODE(":", SQL_NODE_PUNCTUATION));
            $$->append($3);
        };

class_name:
        SQL_TOKEN_NAME
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
        }
;

table_node_ref:
        table_node_with_opt_member_func_call table_primary_as_range_column
            {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            }
    ;

table_node_with_opt_member_func_call:
        table_node_path
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
        }
       ;

table_node_path:
        table_node_path_entry
            {
            $$ = SQL_NEW_DOTLISTRULE;
            $$->append($1);
            }
    |   table_node_path '.' table_node_path_entry
            {
            $1->append($3);
            $$ = $1;
            }
    |   table_node_path ':' table_node_path_entry
            {
            $1->append($3);
            $$ = $1;
            }
    ;

table_node_path_entry:
        SQL_TOKEN_NAME opt_member_function_args
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
        }
    ;

opt_member_function_args:
		%empty {$$ = SQL_NEW_RULE;}
     | '(' function_args_commalist ')'
        {
			$$ = SQL_NEW_RULE;
            $$->append($1 = CREATE_NODE("(", SQL_NODE_PUNCTUATION));
            $$->append($2);
            $$->append($3 = CREATE_NODE(")", SQL_NODE_PUNCTUATION));
		};


opt_column_array_idx:
		%empty %prec SQL_TOKEN_NAME /* shift '.' after NAME: 'X IS (a.b)' is a type predicate */ {$$ = SQL_NEW_RULE;}
	|	SQL_TOKEN_ARRAY_INDEX
		{
			$$ = SQL_NEW_RULE;
			$$->append($1);
		}
;

property_path:
        property_path_entry
        {
            $$ = SQL_NEW_DOTLISTRULE;
            $$->append ($1);
        }
    |   property_path '.' property_path_entry
        {
			auto last = $1->getLast();
			if (last)
				{
				if (last->getFirst()->getNodeType() == SQL_NODE_PUNCTUATION) //'*'
					{
					SQLyyerror(context, "'*' can only occur at the end of property path\n");
					YYERROR;
					}
				}

            $1->append($3);
            $$ = $1;
        }
    ;

property_path_entry:
        SQL_TOKEN_NAME opt_column_array_idx
        {
			$$ = SQL_NEW_RULE;
			$$->append($1);
			$$->append($2);
		}
	|   '*'
        {
            $$ = SQL_NEW_RULE;
            $$->append($1 = CREATE_NODE("*", SQL_NODE_PUNCTUATION));
        }
	|   SQL_TOKEN_DOLLAR
        {
            $$ = SQL_NEW_RULE;
            $$->append($1 = CREATE_NODE("$", SQL_NODE_PUNCTUATION));
        }
    ;

column_ref:
		property_path opt_extract_value
		{
			$$ = SQL_NEW_RULE;
			$$->append($1);
            $$->append($2);
		}



/* the various things you can name */
/* TODO: change to only allow identifiers, i.e. column must not start with number etc. */
column:
        SQL_TOKEN_NAME
    ;

case_expression:
        case_specification
    ;

case_specification:
        simple_case
    |    searched_case
    ;

simple_case:
    SQL_TOKEN_CASE case_operand simple_when_clause_list else_clause SQL_TOKEN_END
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
            $$->append($5);
        }
    ;
searched_case:
    SQL_TOKEN_CASE searched_when_clause_list else_clause SQL_TOKEN_END
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
        }
    ;
simple_when_clause_list:
        simple_when_clause
        {
            $$ = SQL_NEW_LISTRULE;
            $$->append($1);
        }
    |   simple_when_clause_list simple_when_clause
        {
            $1->append($2);
            $$ = $1;
        }
    ;
simple_when_clause:
    SQL_TOKEN_WHEN when_operand_list SQL_TOKEN_THEN result
    {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
        }
    ;
when_operand_list:
        when_operand
        {$$ = SQL_NEW_COMMALISTRULE;
        $$->append($1);}
    |   when_operand_list ',' when_operand
        {$1->append($3);
        $$ = $1;}
    ;
when_operand:
        row_value_constructor_elem
    |    comparison_predicate_part_2
    |    between_predicate_part_2
    |    in_predicate_part_2
    |    character_like_predicate_part_2
    |    null_predicate_part_2
;
searched_when_clause_list:
        searched_when_clause
        {
            $$ = SQL_NEW_LISTRULE;
            $$->append($1);
        }
    |   searched_when_clause_list searched_when_clause
        {
            $1->append($2);
            $$ = $1;
        }
    ;
searched_when_clause:
    SQL_TOKEN_WHEN search_condition SQL_TOKEN_THEN result
    {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
            $$->append($4);
        }
    ;
else_clause:
        %empty {$$ = SQL_NEW_RULE;}
    |    SQL_TOKEN_ELSE result
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
        }
    ;
result:
        result_expression
    ;

result_expression:
    value_exp
    ;

case_operand:
    row_value_constructor_elem
    ;

parameter:
        ':' SQL_TOKEN_NAME
        {
            $$ = SQL_NEW_RULE;
            $$->append($1 = CREATE_NODE(":", SQL_NODE_PUNCTUATION));
            $$->append($2);
        }
    |    '?'
        {
            $$ = SQL_NEW_RULE; // test
            $$->append($1 = CREATE_NODE("?", SQL_NODE_PUNCTUATION));
        }
    ;

range_variable:
        %empty {
            $$ = SQL_NEW_RULE;
        }
    |   opt_as SQL_TOKEN_NAME
        {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
        }
    ;


opt_ecsqloptions_clause:
        %empty {$$ = SQL_NEW_RULE;}
    |   ecsqloptions_clause
    ;

ecsqloptions_clause:
    SQL_TOKEN_ECSQLOPTIONS ecsqloptions_list
        {
        $$ = SQL_NEW_RULE;
        $$->append($1);
        $$->append($2);
        }
    ;

ecsqloptions_list:
    ecsqloptions_list ecsqloption
        {
            $1->append($2);
            $$ = $1;
        }
    |   ecsqloption
        {
            $$ = SQL_NEW_LISTRULE;
            $$->append($1);
        }
    ;

ecsqloption:
   SQL_TOKEN_NAME
            {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            }
   |
   SQL_TOKEN_NAME SQL_EQUAL ecsqloptionvalue
            {
            $$ = SQL_NEW_RULE;
            $$->append($1);
            $$->append($2);
            $$->append($3);
            }
    ;

ecsqloptionvalue:
    literal
  | SQL_TOKEN_NAME
  | SQL_TOKEN_TRUE
  | SQL_TOKEN_FALSE
  | SQL_TOKEN_NULL
  | truth_value
  ;
%%


using namespace ::com::sun::star::sdbc;
using namespace ::com::sun::star::beans;
using namespace ::com::sun::star::uno;
using namespace ::com::sun::star::i18n;
using namespace ::com::sun::star::lang;
using namespace ::com::sun::star::util;
using namespace ::dbtools;

//============================================================
//= a helper for static ascii pseudo-unicode strings
//============================================================
// string constants
struct _ConstAsciiString_
{
    sal_Int32 length;
    sal_Char  const* str;
    //operator Utf8String () const { return Utf8String (str); }
    operator const sal_Char * () const { return str; }
    operator Utf8String() const { return str; }
};

#define IMPLEMENT_CONSTASCII_STRING( name, string ) \
    _ConstAsciiString_ const name = { sizeof(string)-1, string }

IMPLEMENT_CONSTASCII_STRING(ERROR_STR_GENERAL, "Syntax error in SQL expression");
IMPLEMENT_CONSTASCII_STRING(ERROR_STR_VALUE_NO_LIKE, "The value #1 can not be used with LIKE.");
IMPLEMENT_CONSTASCII_STRING(ERROR_STR_FIELD_NO_LIKE, "LIKE can not be used with this field.");
IMPLEMENT_CONSTASCII_STRING(ERROR_STR_INVALID_COMPARE, "The entered criterion can not be compared with this field.");
IMPLEMENT_CONSTASCII_STRING(ERROR_STR_INVALID_DATE_COMPARE, "The field can not be compared with a date.");
IMPLEMENT_CONSTASCII_STRING(ERROR_STR_INVALID_REAL_COMPARE,    "The field can not be compared with a floating point number.");
IMPLEMENT_CONSTASCII_STRING(ERROR_STR_INVALID_INT_COMPARE,    "The field can not be compared with a number.");
IMPLEMENT_CONSTASCII_STRING(ERROR_STR_INVALID_TABLE,    "The database does not contain a table named \"#\".");
IMPLEMENT_CONSTASCII_STRING(ERROR_STR_INVALID_TABLE_OR_QUERY,   "The database does contain neither a table nor a query named \"#\".");
IMPLEMENT_CONSTASCII_STRING(ERROR_STR_INVALID_COLUMN,    "The column \"#1\" is unknown in the table \"#2\".");
IMPLEMENT_CONSTASCII_STRING(ERROR_STR_INVALID_TABLE_EXIST,    "The database already contains a table or view with name \"#\".");
IMPLEMENT_CONSTASCII_STRING(ERROR_STR_INVALID_QUERY_EXIST,    "The database already contains a query with name \"#\".");

IMPLEMENT_CONSTASCII_STRING(KEY_STR_LIKE, "LIKE");
IMPLEMENT_CONSTASCII_STRING(KEY_STR_NOT, "NOT");
IMPLEMENT_CONSTASCII_STRING(KEY_STR_NULL, "NULL");
IMPLEMENT_CONSTASCII_STRING(KEY_STR_TRUE, "True");
IMPLEMENT_CONSTASCII_STRING(KEY_STR_FALSE, "False");
IMPLEMENT_CONSTASCII_STRING(KEY_STR_IS, "IS");
IMPLEMENT_CONSTASCII_STRING(KEY_STR_BETWEEN, "BETWEEN");
IMPLEMENT_CONSTASCII_STRING(KEY_STR_OR, "OR");
IMPLEMENT_CONSTASCII_STRING(KEY_STR_AND, "AND");
IMPLEMENT_CONSTASCII_STRING(KEY_STR_AVG, "AVG");
IMPLEMENT_CONSTASCII_STRING(KEY_STR_COUNT, "COUNT");
IMPLEMENT_CONSTASCII_STRING(KEY_STR_MAX, "MAX");
IMPLEMENT_CONSTASCII_STRING(KEY_STR_MIN, "MIN");
IMPLEMENT_CONSTASCII_STRING(KEY_STR_SUM, "SUM");
IMPLEMENT_CONSTASCII_STRING(KEY_STR_EVERY, "EVERY");
IMPLEMENT_CONSTASCII_STRING(KEY_STR_ANY, "ANY");
IMPLEMENT_CONSTASCII_STRING(KEY_STR_SOME, "SOME");
IMPLEMENT_CONSTASCII_STRING(KEY_STR_STDDEV_POP, "STDDEV_POP");
IMPLEMENT_CONSTASCII_STRING(KEY_STR_STDDEV_SAMP, "STDDEV_SAMP");
IMPLEMENT_CONSTASCII_STRING(KEY_STR_VAR_SAMP, "VAR_SAMP");
IMPLEMENT_CONSTASCII_STRING(KEY_STR_VAR_POP, "VAR_POP");
IMPLEMENT_CONSTASCII_STRING(KEY_STR_COLLECT, "COLLECT");
IMPLEMENT_CONSTASCII_STRING(KEY_STR_FUSION, "FUSION");
IMPLEMENT_CONSTASCII_STRING(KEY_STR_INTERSECTION, "INTERSECTION");

IMPLEMENT_CONSTASCII_STRING(FIELD_STR_NULLDATE, "NullDate");

IMPLEMENT_CONSTASCII_STRING(STR_SQL_TOKEN, "SQL_TOKEN_");

//==========================================================================
//= OParseContext
//==========================================================================
//-----------------------------------------------------------------------------
OParseContext::OParseContext()
{
}

//-----------------------------------------------------------------------------
OParseContext::~OParseContext()
{
}

//-----------------------------------------------------------------------------
Utf8String OParseContext::getErrorMessage(ErrorCode _eCode) const
{
    Utf8String aMsg;
    switch (_eCode)
    {
        case ERROR_GENERAL:                    aMsg = ERROR_STR_GENERAL; break;
        case ERROR_VALUE_NO_LIKE:            aMsg = ERROR_STR_VALUE_NO_LIKE; break;
        case ERROR_FIELD_NO_LIKE:            aMsg = ERROR_STR_FIELD_NO_LIKE; break;
        case ERROR_INVALID_COMPARE:            aMsg = ERROR_STR_INVALID_COMPARE; break;
        case ERROR_INVALID_INT_COMPARE:        aMsg = ERROR_STR_INVALID_INT_COMPARE; break;
        case ERROR_INVALID_DATE_COMPARE:    aMsg = ERROR_STR_INVALID_DATE_COMPARE; break;
        case ERROR_INVALID_REAL_COMPARE:    aMsg = ERROR_STR_INVALID_REAL_COMPARE; break;
        case ERROR_INVALID_TABLE:            aMsg = ERROR_STR_INVALID_TABLE; break;
        case ERROR_INVALID_TABLE_OR_QUERY:  aMsg = ERROR_STR_INVALID_TABLE_OR_QUERY; break;
        case ERROR_INVALID_COLUMN:            aMsg = ERROR_STR_INVALID_COLUMN; break;
        case ERROR_INVALID_TABLE_EXIST:        aMsg = ERROR_STR_INVALID_TABLE_EXIST; break;
        case ERROR_INVALID_QUERY_EXIST:        aMsg = ERROR_STR_INVALID_QUERY_EXIST; break;
        default:
            OSL_ENSURE( false, "OParseContext::getErrorMessage: unknown error code!" );
            break;
    }
    return aMsg;
}

//-----------------------------------------------------------------------------
Utf8String OParseContext::getIntlKeywordAscii(InternationalKeyCode _eKey) const
{
    Utf8String aKeyword;
    switch (_eKey)
    {
        case KEY_LIKE:        aKeyword = KEY_STR_LIKE; break;
        case KEY_NOT:        aKeyword = KEY_STR_NOT; break;
        case KEY_NULL:        aKeyword = KEY_STR_NULL; break;
        case KEY_TRUE:        aKeyword = KEY_STR_TRUE; break;
        case KEY_FALSE:        aKeyword = KEY_STR_FALSE; break;
        case KEY_IS:        aKeyword = KEY_STR_IS; break;
        case KEY_BETWEEN:    aKeyword = KEY_STR_BETWEEN; break;
        case KEY_OR:        aKeyword = KEY_STR_OR; break;
        case KEY_AND:        aKeyword = KEY_STR_AND; break;
        case KEY_AVG:        aKeyword = KEY_STR_AVG; break;
        case KEY_COUNT:        aKeyword = KEY_STR_COUNT; break;
        case KEY_MAX:        aKeyword = KEY_STR_MAX; break;
        case KEY_MIN:        aKeyword = KEY_STR_MIN; break;
        case KEY_SUM:        aKeyword = KEY_STR_SUM; break;
        case KEY_EVERY:     aKeyword = KEY_STR_EVERY; break;
        case KEY_ANY:       aKeyword = KEY_STR_ANY; break;
        case KEY_SOME:      aKeyword = KEY_STR_SOME; break;
        case KEY_COLLECT:   aKeyword = KEY_STR_COLLECT; break;
        case KEY_FUSION:    aKeyword = KEY_STR_FUSION; break;
        case KEY_INTERSECTION:aKeyword = KEY_STR_INTERSECTION; break;
        case KEY_NONE:      break;
        default:
            OSL_ENSURE( false, "OParseContext::getIntlKeywordAscii: unknown key!" );
            break;
    }
    return aKeyword;
}

//-----------------------------------------------------------------------------
IParseContext::InternationalKeyCode OParseContext::getIntlKeyCode(const Utf8String& rToken) const
{
    static IParseContext::InternationalKeyCode Intl_TokenID[] =
    {
        KEY_LIKE, KEY_NOT, KEY_NULL, KEY_TRUE,
        KEY_FALSE, KEY_IS, KEY_BETWEEN, KEY_OR,
        KEY_AND, KEY_AVG, KEY_COUNT, KEY_MAX,
        KEY_MIN, KEY_SUM, KEY_EVERY,KEY_ANY,KEY_SOME,
        KEY_COLLECT,KEY_FUSION,KEY_INTERSECTION
    };

    sal_uInt32 nCount = sizeof Intl_TokenID / sizeof Intl_TokenID[0];
    for (sal_uInt32 i = 0; i < nCount; i++)
    {
        Utf8String aKey = getIntlKeywordAscii(Intl_TokenID[i]);
        if (rToken.EqualsI(aKey))
            return Intl_TokenID[i];
    }

    return KEY_NONE;
}

//------------------------------------------------------------------------------
static Locale& impl_getLocaleInstance( )
{
    static Locale s_aLocale(
        Utf8String("en"),
        Utf8String("US"),
        Utf8String( )
    );
    return s_aLocale;
}

//------------------------------------------------------------------------------
void OParseContext::setDefaultLocale( const ::com::sun::star::lang::Locale& _rLocale )
{
    impl_getLocaleInstance() = _rLocale;
}

//------------------------------------------------------------------------------
Locale OParseContext::getPreferredLocale( ) const
{
    return getDefaultLocale();
}

//------------------------------------------------------------------------------
const Locale& OParseContext::getDefaultLocale()
{
    return impl_getLocaleInstance();
}

//==========================================================================
//= misc
//==========================================================================
// Der (leider globale) yylval fuer die Uebergabe von
// Werten vom Scanner an den Parser. Die globale Variable
// wird nur kurzzeitig verwendet, der Parser liest die Variable
// sofort nach dem Scanner-Aufruf in eine gleichnamige eigene
// Member-Variable.

const double fMilliSecondsPerDay = 86400000.0;

//------------------------------------------------------------------------------


//------------------------------------------------------------------
Utf8String ConvertLikeToken(const OSQLParseNode* pTokenNode, const OSQLParseNode* pEscapeNode, sal_Bool bInternational)
{
    Utf8String aMatchStr;
    if (pTokenNode->isToken())
    {
        sal_Char cEscape = 0;
        if (pEscapeNode->count())
            cEscape = Utf8StringHelper::toChar (pEscapeNode->getChild(1)->getTokenValue());

        // Platzhalter austauschen
        aMatchStr = pTokenNode->getTokenValue();
        const size_t nLen = aMatchStr.size();
        Utf8String sSearch,sReplace;
        if ( bInternational )
        {
            sSearch.append("%_");
            sReplace.append("*?");
        }
        else
        {
            sSearch.append("*?");
            sReplace.append("%_");
        }

        bool wasEscape = false;
        for (size_t i = 0; i < nLen; i++)
        {
                const sal_Char c = aMatchStr[i];
                // SQL standard requires the escape to be followed
                // by a meta-character ('%', '_' or itself), else error
                // We are more lenient here and let it escape anything.
                // Especially since some databases (e.g. Microsoft SQL Server)
                // have more meta-characters than the standard, such as e.g. '[' and ']'
            if (wasEscape)
            {
                wasEscape=false;
                continue;
            }
            if (c == cEscape)
            {
                wasEscape=true;
                continue;
            }
            int match = -1;
            if (c == sSearch[0])
                match=0;
            else if (c == sSearch[1])
                match=1;

            if (match != -1)
            {
                aMatchStr[i] = sReplace[(size_t)match];
            }
        }
    }
    return aMatchStr;
}


//==========================================================================
//= OSQLParser
//==========================================================================

sal_uInt32                OSQLParser::s_nRuleIDs[OSQLParseNode::rule_count + 1];
OSQLParser::RuleIDMap   OSQLParser::s_aReverseRuleIDLookup;
OParseContext            OSQLParser::s_aDefaultContext;

// -------------------------------------------------------------------------
void OSQLParser::setParseTree(OSQLParseNode * pNewParseTree)
    {
    m_pParseTree = pNewParseTree->detach();
    }
//-----------------------------------------------------------------------------

/** Preprocess SQL query: remove comments and invisible Unicode characters.
 *  
 *  See also getComment()/concatComment() implementation for
 *  OQueryController::translateStatement().
 */
static Utf8String preprocessSqlQuery(const Utf8String& rQuery)
{
    // Invisible Unicode character patterns
    struct InvisibleUnicodeCharacters
    {
        const char* bytes;
        int length;
    };
    
    static const InvisibleUnicodeCharacters invisibleChars[] = {
        {"\xE2\x80\x8B", 3},  // U+200B Zero Width Space
        {"\xEF\xBB\xBF", 3},  // U+FEFF Zero Width No-Break Space
        {"\xC2\xA0", 2},      // U+00A0 No-Break Space
        {"\xE2\x80\x8C", 3},  // U+200C Zero Width Non-Joiner
        {"\xE2\x80\x8D", 3},  // U+200D Zero Width Joiner
        {"\xE2\x80\x8E", 3},  // U+200E Left-to-Right Mark
        {"\xE2\x80\x8F", 3},  // U+200F Right-to-Left Mark
        {"\xE2\x81\xA0", 3},  // U+2060 Word Joiner
        {"\xE2\x80\xAF", 3},  // U+202F Narrow No-Break Space
        {"\xE2\x80\x82", 3},  // U+2002 En Space
        {"\xE2\x80\x83", 3},  // U+2003 Em Space
        {"\xE2\x80\x84", 3},  // U+2004 Three-per-Em Space
        {"\xE2\x80\x85", 3},  // U+2005 Four-per-Em Space
        {"\xE2\x80\x86", 3},  // U+2006 Six-per-Em Space
        {"\xE2\x80\x87", 3},  // U+2007 Figure Space
        {"\xE2\x80\x88", 3},  // U+2008 Punctuation Space
        {"\xE2\x80\x89", 3},  // U+2009 Thin Space
        {"\xE2\x80\x8A", 3},  // U+200A Hair Space
    };
    static const int invisibleCharsCount = sizeof(invisibleChars) / sizeof(invisibleChars[0]);

    const sal_Char* pCopy = rQuery.c_str();
    const size_t nQueryLen = rQuery.size();

    bool bInDoubleQuoteString = false;  // "text"
    bool bInSingleQuoteString = false;  // 'text'
    bool bInMultiLineComment = false;   // /* comment */
    bool bInSingleLineComment = false;  // -- or // comment

    // Check if comments exist
    const bool bHasComments = (rQuery.find("--") != Utf8String::npos || rQuery.find("//") != Utf8String::npos || rQuery.find("/*") != Utf8String::npos);
    
    Utf8String aBuf;
    aBuf.reserve(nQueryLen);
    
    for (sal_Int32 i = 0; i < nQueryLen; ++i)
    {
        const sal_Char currentChar = pCopy[i];
        const sal_Char nextChar = (i + 1 < nQueryLen) ? pCopy[i + 1] : '\0';

        const bool bInStringLiteral = bInDoubleQuoteString || bInSingleQuoteString;
        const bool bInComment = bInMultiLineComment || bInSingleLineComment;

        if (!bInComment)
        {
            if (currentChar == '\"' && !bInSingleQuoteString)
                bInDoubleQuoteString = !bInDoubleQuoteString;
            else if (currentChar == '\'' && !bInDoubleQuoteString)
                bInSingleQuoteString = !bInSingleQuoteString;
        }

        if (bHasComments)
        {
            if (bInMultiLineComment)
            {
                if (currentChar == '*' && nextChar == '/')
                {
                    bInMultiLineComment = false;
                    ++i;
                }
                continue;  // Skip all characters inside multi-line comments
            }
            
            // Handle single-line comment closure: newline
            if (bInSingleLineComment)
            {
                if (currentChar == '\n')
                    bInSingleLineComment = false;
                continue;  // Skip all characters inside single-line comments
            }

            if (!bInStringLiteral)
            {
                if (currentChar == '-' && nextChar == '-')
                {
                    bInSingleLineComment = true;
                    continue;
                }
                if (currentChar == '/' && nextChar == '/')
                {
                    bInSingleLineComment = true;
                    continue;
                }
                if (currentChar == '/' && nextChar == '*')
                {
                    bInMultiLineComment = true;
                    ++i;  // Skip the '*'
                    continue;
                }
            }
        }
        
        if (!bInComment)
        {
            // Check for invisible Unicode characters
            if (!bInStringLiteral)
            {
                bool isInvisible = false;
                int invisibleLen = 0;
                
                for (int j = 0; j < invisibleCharsCount; ++j)
                {
                    const int len = invisibleChars[j].length;
                    if (i + len <= nQueryLen && memcmp(&pCopy[i], invisibleChars[j].bytes, len) == 0)
                    {
                        isInvisible  = true;
                        invisibleLen = len;
                        break;
                    }
                }
                
                if (isInvisible)
                {
                    // Replace invisible character with a regular whitespace
                    aBuf.append(" ", 1);
                    i += invisibleLen - 1;  // -1 because the loop will increment as well
                    continue;
                }
            }
            aBuf.append(&currentChar, 1);
        }
    }
    
    return aBuf;
}
//-----------------------------------------------------------------------------
OSQLParseNode* OSQLParser::parseTree (Utf8String& rErrorMessage, Utf8String const& rStatement, sal_Bool bInternational) {
    Utf8String sTemp = preprocessSqlQuery(rStatement);
    m_scanner = std::unique_ptr<OSQLScanner>(new OSQLScanner(sTemp.c_str(), m_pContext, sal_True));
    m_pParseTree = nullptr;
    m_sErrorMessage.clear();
    if (SQLyyparse(this) != 0)
        {
        // only set the error message, if it's not already set
        if (!m_sErrorMessage.size())
            m_sErrorMessage = m_scanner->getErrorMessage();

        rErrorMessage = m_sErrorMessage;
        return nullptr;
        }

    return m_pParseTree;
    }
//-----------------------------------------------------------------------------
Utf8String OSQLParser::TokenIDToStr(sal_uInt32 nTokenID, const IParseContext* pContext)
{
    Utf8String aStr;
    if (pContext)
    {
        IParseContext::InternationalKeyCode eKeyCode = IParseContext::KEY_NONE;
        switch( nTokenID )
        {
            case SQL_TOKEN_LIKE: eKeyCode = IParseContext::KEY_LIKE; break;
            case SQL_TOKEN_NOT: eKeyCode = IParseContext::KEY_NOT; break;
            case SQL_TOKEN_NULL: eKeyCode = IParseContext::KEY_NULL; break;
            case SQL_TOKEN_TRUE: eKeyCode = IParseContext::KEY_TRUE; break;
            case SQL_TOKEN_FALSE: eKeyCode = IParseContext::KEY_FALSE; break;
            case SQL_TOKEN_IS: eKeyCode = IParseContext::KEY_IS; break;
            case SQL_TOKEN_BETWEEN: eKeyCode = IParseContext::KEY_BETWEEN; break;
            case SQL_TOKEN_OR: eKeyCode = IParseContext::KEY_OR; break;
            case SQL_TOKEN_AND: eKeyCode = IParseContext::KEY_AND; break;
            case SQL_TOKEN_AVG: eKeyCode = IParseContext::KEY_AVG; break;
            case SQL_TOKEN_COUNT: eKeyCode = IParseContext::KEY_COUNT; break;
            case SQL_TOKEN_MAX: eKeyCode = IParseContext::KEY_MAX; break;
            case SQL_TOKEN_MIN: eKeyCode = IParseContext::KEY_MIN; break;
            case SQL_TOKEN_SUM: eKeyCode = IParseContext::KEY_SUM; break;
        }
        if ( eKeyCode != IParseContext::KEY_NONE )
            aStr = pContext->getIntlKeywordAscii(eKeyCode);
    }

    if (!aStr.size())
    {
        aStr = yytname[YYTRANSLATE(nTokenID)];
        if (aStr.substr(0, 10) == "SQL_TOKEN_")
        //if(!aStr.compareTo("SQL_TOKEN_",10))
            aStr = aStr.substr(10); //AK: Copy reset of the string into aStr
    }
    return aStr;
}


//-----------------------------------------------------------------------------
Utf8CP OSQLParser::RuleIDToStr(sal_uInt32 nRuleID)
{
    OSL_ENSURE(nRuleID < (sizeof yytname/sizeof yytname[0]), "OSQLParser::RuleIDToStr: Invalid nRuleId!");
    return yytname[nRuleID];
}

//-----------------------------------------------------------------------------
sal_uInt32 OSQLParser::StrToRuleID(const Utf8String & rValue)
{
    // In yysvar nach dem angegebenen Namen suchen, den Index zurueckliefern
    // (oder 0, wenn nicht gefunden)
    static sal_uInt32 nLen = sizeof(yytname)/sizeof(yytname[0]);
    for (sal_uInt32 i = YYTRANSLATE(SQL_TOKEN_INVALIDSYMBOL); i < (nLen-1); i++)
    {
        if (yytname && rValue == yytname[i])
            return i;
    }

    // Nicht gefunden
    return 0;
}

//-----------------------------------------------------------------------------
OSQLParseNode::Rule OSQLParser::RuleIDToRule( sal_uInt32 _nRule )
{
    OSQLParser::RuleIDMap::const_iterator i (s_aReverseRuleIDLookup.find(_nRule));
    if (i == s_aReverseRuleIDLookup.end())
    {
    /*
        SAL_WARN("connectivity.parse",
         "connectivity::OSQLParser::RuleIDToRule cannot reverse-lookup rule. "
         "Reverse mapping incomplete? "
         "_nRule='" << _nRule << "' "
         "yytname[_nRule]='" << yytname[_nRule] << "'");
    */
        return OSQLParseNode::UNKNOWN_RULE;
    }
    else
        return i->second;
}

//-----------------------------------------------------------------------------
sal_uInt32 OSQLParser::RuleID(OSQLParseNode::Rule eRule)
{
    return s_nRuleIDs[(sal_uInt16)eRule];
}

//-----------------------------------------------------------------------------
void OSQLParser::reduceLiteral(OSQLParseNode*& pLiteral, sal_Bool bAppendBlank)
{
    OSL_ENSURE(pLiteral->isRule(), "This is no ::com::sun::star::chaos::Rule");
    OSL_ENSURE(pLiteral->count() == 2, "OSQLParser::ReduceLiteral() Invalid count");
    OSQLParseNode* pTemp = pLiteral;
    Utf8String aValue(pLiteral->getChild(0)->getTokenValue());
    if (bAppendBlank)
    {
        aValue.append(" ");
    }

    aValue.append(pLiteral->getChild(1)->getTokenValue());

    pLiteral = m_scanner->NewNode(aValue,SQL_NODE_STRING);
    delete pTemp;
}

// -------------------------------------------------------------------------
void OSQLParser::error( const sal_Char* fmt)
{
    if(!m_sErrorMessage.size())
    {
        Utf8String sStr(fmt);
        Utf8String sSQL_TOKEN("SQL_TOKEN_");

        size_t nPos1 = sStr.find(sSQL_TOKEN);
        if(nPos1 != Utf8String::npos)
        {
            Utf8String sFirst  = sStr.substr(0,nPos1);
            size_t nPos2 = sStr.find(sSQL_TOKEN,nPos1+1);
            if(nPos2 != Utf8String::npos)
            {
                Utf8String sSecond = sStr.substr(nPos1+sSQL_TOKEN.size(),nPos2-nPos1-sSQL_TOKEN.size());
                sFirst  += sSecond;
                sFirst  += sStr.substr(nPos2+sSQL_TOKEN.size());
            }
            else
                sFirst += sStr.substr(nPos1+sSQL_TOKEN.size());

            m_sErrorMessage = sFirst;
        }
        else
            m_sErrorMessage = sStr;

        Utf8String aError = m_scanner->getErrorMessage();
        if(aError.size())
        {
            m_sErrorMessage += ", ";
            m_sErrorMessage += aError;
        }
    }
}
// -------------------------------------------------------------------------
int OSQLParser::SQLlex(YYSTYPE* val)
{
    return m_scanner->SQLlex(val);
}

#if defined __SUNPRO_CC
#pragma enable_warn
#elif defined _MSC_VER
#pragma warning(pop)
#endif
