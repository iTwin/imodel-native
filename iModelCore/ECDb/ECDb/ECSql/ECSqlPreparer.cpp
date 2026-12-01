/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#include "ECDbPch.h"
#include <string>

USING_NAMESPACE_BENTLEY_EC

BEGIN_BENTLEY_SQLITE_EC_NAMESPACE

//************** ECSqlPreparer *******************************
//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlPreparer::Prepare(Utf8StringR nativeSql, ECSqlPrepareContext& context, Exp const& exp)
    {
    if (&context.GetDataSourceConnection() != &context.GetECDb() && (Exp::Type::Select != exp.GetType() && Exp::Type::CommonTable != exp.GetType()))
        {
        context.Issues().Report(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0507,
            "Only SELECT queries can be executed against a separate data source connection.");
        return ECSqlStatus::Error;
        }

    switch (exp.GetType())
        {
            case Exp::Type::CommonTable:
            {
            ECSqlStatus status = ECSqlSelectPreparer::Prepare(context, exp.GetAs<CommonTableExp>());
            if (!status.IsSuccess())
                return status;

            break;
            }
            case Exp::Type::Select:
            {
            ECSqlStatus status = ECSqlSelectPreparer::Prepare(context, exp.GetAs<SelectStatementExp>());
            if (!status.IsSuccess())
                return status;

            break;
            }

            case Exp::Type::Insert:
            {
            ECSqlStatus status = ECSqlInsertPreparer::Prepare(context, exp.GetAs<InsertStatementExp>());
            if (!status.IsSuccess())
                return status;

            break;
            }

            case Exp::Type::Update:
            {
            ECSqlStatus status = ECSqlUpdatePreparer::Prepare(context, exp.GetAs<UpdateStatementExp>());
            if (!status.IsSuccess())
                return status;

            break;
            }

            case Exp::Type::Delete:
            {
            ECSqlStatus status = ECSqlDeletePreparer::Prepare(context, exp.GetAs<DeleteStatementExp>());
            if (!status.IsSuccess())
                return status;

            break;
            }

            default:
                BeAssert(false && "Programmer error in ECSqlPreparer::Preparer.");
                return ECSqlStatus::Error;
        }

    context.GetAnchors().ExecutePendingReplacements(context.GetSqlBuilder());
    nativeSql.assign(context.GetSqlBuilder().GetSql());
    return ECSqlStatus::Success;
    }

//************** ECSqlExpPreparer *******************************

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::ValidateUnquotedName(ECSqlPrepareContext& ctx, Utf8StringCR name)
    {
    // ECSQL accepts quoted names with any characters. Unquoted in SQLite SQL, such a name could change the statement.
    bool isPlainIdentifier = !name.empty() && !(name[0] >= '0' && name[0] <= '9') && name[0] != '$';
    for (size_t i = 0; isPlainIdentifier && i < name.size(); ++i)
        {
        const unsigned char c = static_cast<unsigned char>(name[i]);
        isPlainIdentifier = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '$' || c >= 0x80;
        }

    if (!isPlainIdentifier)
        {
        ctx.Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0751,
            "Invalid name '%s'. Names of functions, common table expressions and their columns, windows and table-valued function aliases may only contain letters, digits and underscores.", name.c_str());
        return ECSqlStatus::InvalidECSql;
        }

    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::AppendUnquotedName(NativeSqlBuilder& builder, ECSqlPrepareContext& ctx, Utf8StringCR name)
    {
    ECSqlStatus status = ValidateUnquotedName(ctx, name);
    if (status.IsSuccess())
        builder.Append(name);

    return status;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareAllOrAnyExp(ECSqlPrepareContext& ctx, AllOrAnyExp const& exp)
    {
    const BooleanSqlOperator op = exp.GetOperator();
    if (op != BooleanSqlOperator::EqualTo &&
       op != BooleanSqlOperator::GreaterThanOrEqualTo &&
       op != BooleanSqlOperator::GreaterThan &&
       op != BooleanSqlOperator::LessThanOrEqualTo &&
       op != BooleanSqlOperator::LessThan &&
       op != BooleanSqlOperator::NotEqualTo)
        {
        BeAssert(false && "Incorrect Boolean operator before ALL/ANY/SOME");
        return ECSqlStatus::InvalidECSql;
        }

    SqlCompareListType type = exp.GetCompareType();
    if (type == SqlCompareListType::All)
        ctx.GetSqlBuilder().Append("NOT").AppendSpace();

    ctx.GetSqlBuilder().Append("EXISTS").AppendParenLeft();

    SelectStatementExp const* selectSubquery = (exp.GetSubquery())->GetQuery<SelectStatementExp>();
    if(selectSubquery != nullptr)
        {
        ECSqlStatus stat = ECSqlSelectPreparer::Prepare(ctx, *selectSubquery);
        if (!stat.IsSuccess())
            return stat;

        // Subquery insertion begins
        return InsertSubquery(ctx, exp, *selectSubquery, type, op);
        // Subquery insertion ends
        }
    CommonTableExp const* cteSubquery = (exp.GetSubquery())->GetQuery<CommonTableExp>();
    if(cteSubquery != nullptr)
        {
        ECSqlStatus stat = ECSqlSelectPreparer::Prepare(ctx, *cteSubquery);
        if (!stat.IsSuccess())
            return stat;
        // Subquery insertion begins
        return InsertSubquery(ctx, exp, *(cteSubquery->GetQuery()), type, op);
        // Subquery insertion ends
        }
    BeAssert(false && "ECSqlExpPreparer::PrepareAllOrAnyExp> SubqueryExp must have a child of type either SelectStatementExp or CommonTableExp.");
    return ECSqlStatus::InvalidECSql;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+--------
//static
ECSqlStatus ECSqlExpPreparer::InsertSubquery(ECSqlPrepareContext& ctx, AllOrAnyExp const& exp, SelectStatementExp const& selectSubquery, SqlCompareListType const& type, BooleanSqlOperator const& op)
    {
    SingleSelectStatementExp const& subquerySelect = selectSubquery.GetFirstStatement();
    NativeSqlBuilder queryToReplace;
    NativeSqlBuilder allOrAnyQuery;
    bool trailingParen = false;
    if (subquerySelect.GetWhere() == nullptr)
        {
        ECSqlSelectPreparer::PreparePartial(queryToReplace, ctx, selectSubquery);

        if (FromExp const* fromExp = subquerySelect.GetFrom())
            {
            queryToReplace.AppendSpace().Append("FROM").AppendSpace();
            bool isFirstItem = true;
            for (Exp const* classRefExp : fromExp->GetChildren())
                {
                if (!isFirstItem)
                    queryToReplace.AppendComma();
                PrepareClassRefExp(queryToReplace, ctx, classRefExp->GetAs<ClassRefExp>());
                isFirstItem = false;
                }
            }

        allOrAnyQuery.Append(queryToReplace).AppendSpace().Append("WHERE").AppendSpace();
        }
    else
        {
        NativeSqlBuilder insert;
        ECSqlExpPreparer::PrepareSearchConditionExp(insert, ctx, *subquerySelect.GetWhere()->GetSearchConditionExp());

        queryToReplace.Append("WHERE").AppendSpace();
        allOrAnyQuery.Append(queryToReplace).AppendParenLeft().Append(insert).AppendParenRight().AppendSpace().Append("AND").AppendSpace().AppendParenLeft();
        queryToReplace.Append(insert);
        trailingParen = true;
        }

    NativeSqlBuilder::List nativeSqlSnippets;
    ECSqlStatus stat = PrepareValueExp(nativeSqlSnippets, ctx, *exp.GetOperand());
    if (stat != ECSqlStatus::Success)
        return stat;

    BeAssert(nativeSqlSnippets.size() == 1);
    NativeSqlBuilder operand = nativeSqlSnippets.at(0);

    bool isFirstItem = true;
    switch (type)
        {
        case SqlCompareListType::All:
            {
            
            for (Exp const* childExp : subquerySelect.GetSelection()->GetChildren())
                {
                if (!isFirstItem)
                    allOrAnyQuery.AppendSpace().Append("AND").AppendSpace();

                NativeSqlBuilder::List selectClauseItemNativeSqlSnippets;
                ctx.SetCreateField(false); // This is added so that when we create derived property expression from here we don't create additional fields for the select statement because in ALL we only need the fields for the first select statement not the second one
                auto prepStat = ECSqlSelectPreparer::PrepareDerivedPropertyExp(selectClauseItemNativeSqlSnippets, ctx, childExp->GetAs<DerivedPropertyExp>(), 1);
                ctx.SetCreateField(true); // The flag is reverted here
                if (!prepStat.IsSuccess())
                    return prepStat;
                if(selectClauseItemNativeSqlSnippets.size() == 0)
                {
                    BeAssert(false && "Failed to prepare derived property expression of the select statement for the final WHERE check inside ALL");
                    return ECSqlStatus::Error;
                }
                allOrAnyQuery.Append(selectClauseItemNativeSqlSnippets[0]).AppendSpace();
                if (op == BooleanSqlOperator::EqualTo)
                    allOrAnyQuery.Append(ExpHelper::ToSql(BooleanSqlOperator::NotEqualTo));
                else if (op == BooleanSqlOperator::NotEqualTo)
                    allOrAnyQuery.Append(ExpHelper::ToSql(BooleanSqlOperator::EqualTo));
                else
                    allOrAnyQuery.Append(ExpHelper::ToSql(op));
                allOrAnyQuery.AppendSpace().Append(operand);
                isFirstItem = false;
                }
            if (trailingParen)
                allOrAnyQuery.AppendParenRight();
            break;
            }
            
        case SqlCompareListType::Any:
        case SqlCompareListType::Some:
            {
            for (Exp const* childExp : subquerySelect.GetSelection()->GetChildren())
                {
                if (!isFirstItem)
                    allOrAnyQuery.AppendSpace().Append("OR").AppendSpace();

                NativeSqlBuilder::List selectClauseItemNativeSqlSnippets;
                ctx.SetCreateField(false); // This is added so that when we create derived property expression from here we don't create additional fields for the select statement because in ANY or SOME we only need the fields for the first select statement not the second one
                auto prepStat = ECSqlSelectPreparer::PrepareDerivedPropertyExp(selectClauseItemNativeSqlSnippets, ctx, childExp->GetAs<DerivedPropertyExp>(),1);
                ctx.SetCreateField(true); // The flag is reverted here
                if (!prepStat.IsSuccess())
                    return prepStat;
                if(selectClauseItemNativeSqlSnippets.size() == 0)
                {
                    BeAssert(false && "Failed to prepare derived property expression of the select statement ffor the final WHERE check inside ANY or SOME");
                    return ECSqlStatus::Error;
                }
                allOrAnyQuery.Append(operand).AppendSpace().Append(ExpHelper::ToSql(op)).AppendSpace().Append(selectClauseItemNativeSqlSnippets[0]);
                isFirstItem = false;
                }
            if (trailingParen)
                allOrAnyQuery.AppendParenRight();
            break;
            }
        default:
            BeAssert(false && "Unhandled SqlCompareListType case.");
            return ECSqlStatus::Error;
        }

    ctx.GetSqlBuilder().Replace(queryToReplace.GetSql().c_str(), allOrAnyQuery.GetSql().c_str()).AppendParenRight();
    return ECSqlStatus::Success;
    }
//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+--------
//static
ECSqlStatus ECSqlExpPreparer::PrepareBetweenRangeValueExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, BetweenRangeValueExp const& exp)
    {
    NativeSqlBuilder::List lowerBoundSqlTokens;
    ECSqlStatus status = PrepareValueExp(lowerBoundSqlTokens, ctx, *exp.GetLowerBoundOperand());
    if (!status.IsSuccess())
        return status;

    NativeSqlBuilder::List upperBoundSqlTokens;
    status = PrepareValueExp(upperBoundSqlTokens, ctx, *exp.GetUpperBoundOperand());
    if (!status.IsSuccess())
        return status;

    const size_t tokenCount = lowerBoundSqlTokens.size();
    if (tokenCount != upperBoundSqlTokens.size())
        {
        ctx.Issues().Report(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0509,
            "Type mismatch between lower bound operand and upper bound operand in BETWEEN expression.");
        return ECSqlStatus::InvalidECSql;
        }

    for (size_t i = 0; i < tokenCount; i++)
        {
        NativeSqlBuilder sql;
        if (exp.HasParentheses())
            sql.AppendParenLeft();

        sql.Append(lowerBoundSqlTokens[i]).Append(" AND ").Append(upperBoundSqlTokens[i]);
        if (exp.HasParentheses())
            sql.AppendParenRight();

        nativeSqlSnippets.push_back(sql);
        }

    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareBinaryValueExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, BinaryValueExp const& exp)
    {
    NativeSqlBuilder::List lhsSqlTokens;
    ECSqlStatus status = PrepareValueExp(lhsSqlTokens, ctx, *exp.GetLeftOperand());
    if (!status.IsSuccess())
        return status;

    NativeSqlBuilder::List rhsSqlTokens;
    status = PrepareValueExp(rhsSqlTokens, ctx, *exp.GetRightOperand());
    if (!status.IsSuccess())
        return status;

    const size_t tokenCount = lhsSqlTokens.size();
    if (tokenCount != rhsSqlTokens.size())
        {
        BeAssert(false && "Expression could not be translated into SQLite SQL. Operands yielded different number of SQLite SQL expressions.");
        return ECSqlStatus::Error;
        }

    for (size_t i = 0; i < tokenCount; i++)
        {
        NativeSqlBuilder nativeSqlBuilder;
        if (exp.HasParentheses())
            nativeSqlBuilder.AppendParenLeft();

        nativeSqlBuilder.Append(lhsSqlTokens[i]).AppendSpace().Append(ExpHelper::ToSql(exp.GetOperator())).AppendSpace().Append(rhsSqlTokens[i]);

        if (exp.HasParentheses())
            nativeSqlBuilder.AppendParenRight();

        nativeSqlSnippets.push_back(nativeSqlBuilder);
        }

    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareBinaryBooleanExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, BinaryBooleanExp const& exp)
    {
    const BooleanSqlOperator op = exp.GetOperator();
    ComputedExp const* lhsOperand = exp.GetLeftOperand();
    ComputedExp const* rhsOperand = exp.GetRightOperand();

    const bool lhsIsNullExp = !lhsOperand->IsParameterExp() && lhsOperand->GetTypeInfo().IsNull();
    const bool rhsIsNullExp = !rhsOperand->IsParameterExp() && rhsOperand->GetTypeInfo().IsNull();

    NativeSqlBuilder::List lhsNativeSqlSnippets;
    NativeSqlBuilder::List rhsNativeSqlSnippets;
    if (!lhsIsNullExp)
        {
        ECSqlStatus status = PrepareComputedExp(lhsNativeSqlSnippets, ctx, *lhsOperand);
        if (!status.IsSuccess())
            return status;

        if (lhsNativeSqlSnippets.empty())
            {
            BeAssert(false && "Expression was translated into an empty SQLite SQL expression.");
            return ECSqlStatus::Error;
            }

        }

    if (!rhsIsNullExp)
        {
        ECSqlStatus status = PrepareComputedExp(rhsNativeSqlSnippets, ctx, *rhsOperand);
        if (!status.IsSuccess())
            return status;

        if (rhsNativeSqlSnippets.empty())
            {
            BeAssert(false && "Expression was translated into an empty SQLite SQL expression.");
            return ECSqlStatus::Error;
            }
        }

    if (lhsIsNullExp)
        {
        //if both operands are NULL, pass 1 as sql snippet count
        size_t targetSqliteSnippetCount = rhsIsNullExp ? 1 : rhsNativeSqlSnippets.size();
        PrepareNullExp(lhsNativeSqlSnippets, ctx, *lhsOperand, targetSqliteSnippetCount);
        }

    if (rhsIsNullExp)
        PrepareNullExp(rhsNativeSqlSnippets, ctx, *rhsOperand, lhsNativeSqlSnippets.size());

    const size_t nativeSqlSnippetCount = lhsNativeSqlSnippets.size();
    if (nativeSqlSnippetCount != rhsNativeSqlSnippets.size())
        {
        BeAssert(false && "Expression could not be translated into SQLite SQL. Operands yielded different number of SQLite SQL expressions.");
        return ECSqlStatus::Error;
        }


    const BooleanSqlOperator logicalCompoundOp = DetermineCompoundLogicalOpForCompoundExpressions(op);
    const bool wrapInParens = exp.HasParentheses() || nativeSqlSnippetCount > 1;

    NativeSqlBuilder sqlBuilder;
    if (wrapInParens)
        sqlBuilder.AppendParenLeft();

    const bool wrapOpInSpaces = op != BooleanSqlOperator::EqualTo &&
        op != BooleanSqlOperator::GreaterThan &&
        op != BooleanSqlOperator::GreaterThanOrEqualTo &&
        op != BooleanSqlOperator::LessThan &&
        op != BooleanSqlOperator::LessThanOrEqualTo;

    if (rhsOperand->GetType() == Exp::Type::TypeList)
        {
        // TypeList predicate
        sqlBuilder.Append(lhsNativeSqlSnippets[0]);
        if (op == BooleanSqlOperator::IsNot)
            sqlBuilder.Append(" NOT ");
        else
            sqlBuilder.AppendSpace();
        sqlBuilder.Append(rhsNativeSqlSnippets[0]);
        }
    else
        {
        bool isFirstSnippet = true;
        for (size_t i = 0; i < nativeSqlSnippetCount; i++)
            {
            if (!isFirstSnippet)
                sqlBuilder.AppendSpace().Append(ExpHelper::ToSql(logicalCompoundOp)).AppendSpace();

            sqlBuilder.Append(lhsNativeSqlSnippets[i]);
            if (wrapOpInSpaces)
                sqlBuilder.AppendSpace();

            sqlBuilder.Append(ExpHelper::ToSql(op));
            if (wrapOpInSpaces)
                sqlBuilder.AppendSpace();

            sqlBuilder.Append(rhsNativeSqlSnippets[i]);
            isFirstSnippet = false;
            }
        }
    if (wrapInParens)
        sqlBuilder.AppendParenRight();

    nativeSqlSnippets.push_back(sqlBuilder);
    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareBooleanExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, BooleanExp const& exp)
    {
    switch (exp.GetType())
        {
            case Exp::Type::AllOrAny:
                return PrepareAllOrAnyExp(ctx, exp.GetAs<AllOrAnyExp>());
            case Exp::Type::BinaryBoolean:
                return PrepareBinaryBooleanExp(nativeSqlSnippets, ctx, exp.GetAs<BinaryBooleanExp>());
            case Exp::Type::BooleanFactor:
                return PrepareBooleanFactorExp(nativeSqlSnippets, ctx, exp.GetAs<BooleanFactorExp>());
            case Exp::Type::SubqueryTest:
                return PrepareSubqueryTestExp(nativeSqlSnippets, ctx, exp.GetAs<SubqueryTestExp>());
            case Exp::Type::UnaryPredicate:
                return PrepareUnaryPredicateExp(nativeSqlSnippets, ctx, exp.GetAs<UnaryPredicateExp>());

            default:
                BeAssert(false && "ECSqlPreparer::PrepareBooleanExp> Case not handled");
                return ECSqlStatus::Error;
        }
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareBooleanFactorExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, BooleanFactorExp const& exp)
    {
    NativeSqlBuilder::List operandSqlSnippets;
    ECSqlStatus status = PrepareBooleanExp(operandSqlSnippets, ctx, *exp.GetOperand());
    if (!status.IsSuccess())
        return status;

    for (NativeSqlBuilder const& operandSqlSnippet : operandSqlSnippets)
        {
        NativeSqlBuilder sqlBuilder;
        if (exp.HasParentheses())
            sqlBuilder.AppendParenLeft();

        if (exp.HasNotOperator())
            sqlBuilder.Append("NOT ");

        sqlBuilder.Append(operandSqlSnippet);

        if (exp.HasParentheses())
            sqlBuilder.AppendParenRight();

        nativeSqlSnippets.push_back(sqlBuilder);
        }

    return ECSqlStatus::Success;
    }

namespace
{
//---------------------------------------------------------------------------------------
// Layout strings describe EC values to the _ecsql_cast SQL function (see ECSqlCastFunc)
//---------------------------------------------------------------------------------------
Utf8CP GetPrimitiveLayout(PrimitiveType primType, Utf8StringCR extendedTypeName, DateTime::Info const* dtInfo)
    {
    switch (primType)
        {
            case PRIMITIVETYPE_Integer:
                return ECSqlCastFunc::LayoutInt();
            case PRIMITIVETYPE_Long:
                return CastExp::GetSpecialTarget(extendedTypeName) == CastExp::SpecialTarget::IdFamily ? ECSqlCastFunc::LayoutId() : ECSqlCastFunc::LayoutLong();
            case PRIMITIVETYPE_Double:
                return ECSqlCastFunc::LayoutDouble();
            case PRIMITIVETYPE_Boolean:
                return ECSqlCastFunc::LayoutBool();
            case PRIMITIVETYPE_String:
                return ECSqlCastFunc::LayoutString();
            case PRIMITIVETYPE_Binary:
                return extendedTypeName.EqualsIAscii(EXTENDEDTYPENAME_BeGuid) ? ECSqlCastFunc::LayoutGuid() : ECSqlCastFunc::LayoutBinary();
            case PRIMITIVETYPE_IGeometry:
                return ECSqlCastFunc::LayoutGeometry();
            case PRIMITIVETYPE_Point2d:
                return ECSqlCastFunc::LayoutPoint2d();
            case PRIMITIVETYPE_Point3d:
                return ECSqlCastFunc::LayoutPoint3d();
            case PRIMITIVETYPE_DateTime:
                return ECSqlCastFunc::LayoutDateTime(dtInfo != nullptr ? *dtInfo : DateTime::Info());
            default:
                BeAssert(false && "Unhandled primitive type");
                return ECSqlCastFunc::LayoutString();
        }
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void AppendStructLayout(Utf8StringR layout, int& columnCount, ECStructClassCR structType);

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void AppendPropertyLayout(Utf8StringR layout, int& columnCount, ECPropertyCR prop)
    {
    if (prop.GetIsPrimitive())
        {
        PrimitiveECPropertyCR primProp = *prop.GetAsPrimitiveProperty();
        DateTime::Info dtInfo;
        if (primProp.GetType() == PRIMITIVETYPE_DateTime)
            CoreCustomAttributeHelper::GetDateTimeInfo(dtInfo, prop);

        layout.append("\"").append(GetPrimitiveLayout(primProp.GetType(), primProp.GetExtendedTypeName(), &dtInfo)).append("\"");
        columnCount += primProp.GetType() == PRIMITIVETYPE_Point2d ? 2 : (primProp.GetType() == PRIMITIVETYPE_Point3d ? 3 : 1);
        return;
        }

    if (prop.GetIsStruct())
        {
        AppendStructLayout(layout, columnCount, prop.GetAsStructProperty()->GetType());
        return;
        }

    columnCount++;
    if (prop.GetIsPrimitiveArray())
        {
        PrimitiveArrayECPropertyCR arrayProp = *prop.GetAsPrimitiveArrayProperty();
        DateTime::Info dtInfo;
        if (arrayProp.GetPrimitiveElementType() == PRIMITIVETYPE_DateTime)
            CoreCustomAttributeHelper::GetDateTimeInfo(dtInfo, prop);

        layout.append("{\"a\":\"").append(GetPrimitiveLayout(arrayProp.GetPrimitiveElementType(), arrayProp.GetExtendedTypeName(), &dtInfo)).append("\"}");
        return;
        }

    if (prop.GetIsStructArray())
        {
        int dummy = 0;
        layout.append("{\"a\":");
        AppendStructLayout(layout, dummy, prop.GetAsStructArrayProperty()->GetStructElementType());
        layout.append("}");
        return;
        }

    BeAssert(false && "Unexpected struct member property kind");
    layout.append("\"str\"");
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
void AppendStructLayout(Utf8StringR layout, int& columnCount, ECStructClassCR structType)
    {
    layout.append("{\"m\":[");
    bool isFirst = true;
    // Same member order as used when preparing struct values (see PrepareNullCastExp)
    for (ECPropertyCP prop : structType.GetProperties(true))
        {
        if (!isFirst)
            layout.append(",");

        layout.append("[\"").append(prop->GetName()).append("\",");
        AppendPropertyLayout(layout, columnCount, *prop);
        layout.append("]");
        isFirst = false;
        }
    layout.append("]}");
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
Utf8String GetArrayElementLayout(ECSqlTypeInfo const& arrayType)
    {
    if (arrayType.GetKind() == ECSqlTypeInfo::Kind::StructArray)
        {
        Utf8String layout;
        int dummy = 0;
        AppendStructLayout(layout, dummy, arrayType.GetStructType());
        return layout;
        }

    const PrimitiveType elemType = arrayType.GetPrimitiveType();
    DateTime::Info dtInfo;
    if (elemType == PRIMITIVETYPE_DateTime)
        dtInfo = arrayType.GetDateTimeInfo();

    return Utf8PrintfString("\"%s\"", GetPrimitiveLayout(elemType, arrayType.GetExtendedTypeName(), &dtInfo));
    }

//---------------------------------------------------------------------------------------
// The SQLite storage type of a column mapped to a class property matches its ECSQL type.
// Computed values, including subquery, CTE and compound select columns, can hold any storage type.
// @bsimethod
//---------------------------------------------------------------------------------------
bool IsMappedPropertyColumn(ValueExp const& exp)
    {
    if (exp.GetType() != Exp::Type::PropertyName)
        return false;

    // same dispatch as ECSqlPropertyNameExpPreparer::Prepare
    PropertyNameExp const& propNameExp = exp.GetAs<PropertyNameExp>();
    RangeClassRefExp const* classRef = propNameExp.GetClassRefExp();
    return !propNameExp.IsPropertyRef() && !propNameExp.IsVirtualProperty() && classRef != nullptr && classRef->GetType() == Exp::Type::ClassName;
    }

//---------------------------------------------------------------------------------------
// @bsimethod
//---------------------------------------------------------------------------------------
Utf8String JoinSnippets(NativeSqlBuilder::List const& snippets)
    {
    Utf8String sql;
    for (NativeSqlBuilder const& snippet : snippets)
        {
        if (!sql.empty())
            sql.append(",");
        sql.append(snippet.GetSql());
        }
    return sql;
    }
}

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareCastExpToString(Utf8StringR sql, ECSqlPrepareContext& ctx, CastExp const& exp, NativeSqlBuilder::List const& operandSnippets)
    {
    ECSqlTypeInfo const& sourceType = exp.GetCastOperand()->GetTypeInfo();
    Utf8StringCR first = operandSnippets[0].GetSql();
    if (exp.GetCastOperand()->IsParameterExp())
        {
        sql = first;
        return ECSqlStatus::Success;
        }

    if (sourceType.IsNavigation())
        {
        if (operandSnippets.size() > 2)
            return ECSqlStatus::Error;

        sql.Sprintf(SQLFUNC_ECSqlCast "_nav_text(%s)", JoinSnippets(operandSnippets).c_str());
        return ECSqlStatus::Success;
        }

    if (sourceType.IsStruct())
        {
        Utf8String layout;
        int columnCount = 0;
        AppendStructLayout(layout, columnCount, sourceType.GetStructType());
        if (columnCount != (int) operandSnippets.size())
            {
            ctx.Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0757,
                "Cannot convert struct value to TEXT in '%s': the struct value has an unexpected number of SQL columns (%d instead of %d).",
                exp.ToECSql().c_str(), (int) operandSnippets.size(), columnCount);
            return ECSqlStatus::InvalidECSql;
            }

        sql.Sprintf(SQLFUNC_ECSqlCast "_struct_text('%s',%s)", LiteralValueExp::EscapeStringLiteral(layout).c_str(), JoinSnippets(operandSnippets).c_str());
        return ECSqlStatus::Success;
        }

    if (sourceType.IsArray())
        {
        sql.Sprintf(SQLFUNC_ECSqlCast "_arr_text('%s',%s)", LiteralValueExp::EscapeStringLiteral(GetArrayElementLayout(sourceType)).c_str(), first.c_str());
        return ECSqlStatus::Success;
        }

    BeAssert(sourceType.IsPrimitive());
    if (sourceType.IsPoint())
        {
        sql.Sprintf(SQLFUNC_ECSqlCast "_pt_text(%s)", JoinSnippets(operandSnippets).c_str());
        return ECSqlStatus::Success;
        }

    switch (sourceType.GetPrimitiveType())
        {
            case PRIMITIVETYPE_String:
                sql = first;
                break;
            case PRIMITIVETYPE_DateTime:
                sql.Sprintf(SQLFUNC_ECSqlCast "_dt_text(%s,'%s')", first.c_str(), ECSqlCastFunc::LayoutDateTime(sourceType.GetDateTimeInfo()));
                break;
            case PRIMITIVETYPE_Boolean:
                sql.Sprintf(SQLFUNC_ECSqlCast "_bool_text(%s)", first.c_str());
                break;
            case PRIMITIVETYPE_Binary:
                if (sourceType.GetExtendedTypeName().EqualsIAscii(EXTENDEDTYPENAME_BeGuid))
                    sql.Sprintf(SQLFUNC_GuidToStr "(%s)", first.c_str());
                else
                    sql.Sprintf(SQLFUNC_ECSqlCast "_base64(%s)", first.c_str());
                break;
            case PRIMITIVETYPE_IGeometry:
                sql.Sprintf(SQLFUNC_ECSqlCast "_geom_text(%s)", first.c_str());
                break;
            case PRIMITIVETYPE_Long:
                // Ids are unsigned 64-bit values stored as signed SQLite integers
                if (CastExp::GetSpecialTarget(sourceType.GetExtendedTypeName()) == CastExp::SpecialTarget::IdFamily)
                    sql.Sprintf(SQLFUNC_IdToHex "(%s)", first.c_str());
                else
                    sql.Sprintf("CAST(%s AS TEXT)", first.c_str());
                break;
            default:
                sql.Sprintf("CAST(%s AS TEXT)", first.c_str());
                break;
        }

    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// Computed values, including derived-table and CTE columns, can have a different
// SQLite storage type from their ECSQL type.
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
static bool NeedsNumericStorageCast(PrimitiveType targetType)
    {
    return targetType == PRIMITIVETYPE_Double || targetType == PRIMITIVETYPE_Integer || targetType == PRIMITIVETYPE_Long;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareCastExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, CastExp const& exp)
    {
    ValueExp const* castOperand = exp.GetCastOperand();
    const bool isParameter = castOperand->IsParameterExp();
    ECSqlTypeInfo const& sourceType = castOperand->GetTypeInfo();
    ECSqlTypeInfo const& targetType = exp.GetTypeInfo();

    if (!isParameter && sourceType.IsNull())
        return PrepareNullCastExp(nativeSqlSnippets, ctx, exp);

    NativeSqlBuilder::List operandSnippets;
    ECSqlStatus stat = PrepareValueExp(operandSnippets, ctx, *castOperand);
    if (!stat.IsSuccess())
        return stat;

    if (operandSnippets.empty())
        {
        BeAssert(false && "Preparing CAST operand did not return a SQLite SQL expression.");
        return ECSqlStatus::Error;
        }

    auto pushSnippet = [&nativeSqlSnippets, &exp] (Utf8StringCR sql)
        {
        NativeSqlBuilder builder;
        if (exp.HasParentheses())
            builder.AppendParenLeft();
        builder.Append(sql);
        if (exp.HasParentheses())
            builder.AppendParenRight();
        nativeSqlSnippets.push_back(builder);
        };

    auto passThrough = [&operandSnippets, &pushSnippet] ()
        {
        for (NativeSqlBuilder const& snippet : operandSnippets)
            pushSnippet(snippet.GetSql());
        return ECSqlStatus::Success;
        };

    if (targetType.IsStruct() || targetType.IsArray())
        return passThrough();

    Utf8StringCR first = operandSnippets[0].GetSql();
    Utf8String sql;
    // Computed values can be text or integral reals even when typed as integers (e.g. compound selects), so they are converted.
    const bool convertToId = !isParameter && (sourceType.IsString() || !IsMappedPropertyColumn(*castOperand));
    switch (exp.GetSpecialTarget())
        {
            case CastExp::SpecialTarget::IdFamily:
                if (convertToId)
                    sql.Sprintf(SQLFUNC_ECSqlCast "_id(%s)", first.c_str());
                else
                    sql = first; //mapped integer columns, parameters, and the Id column of a mapped navigation property
                pushSnippet(sql);
                return ECSqlStatus::Success;

            case CastExp::SpecialTarget::ClassName:
                if (convertToId)
                    sql.Sprintf(SQLFUNC_ClassName "(" SQLFUNC_ECSqlCast "_id(%s),0)", first.c_str());
                else
                    sql.Sprintf(SQLFUNC_ClassName "(%s,0)", first.c_str());
                pushSnippet(sql);
                return ECSqlStatus::Success;

            case CastExp::SpecialTarget::Json:
                sql.Sprintf(SQLFUNC_ECSqlCast "_json(%s)", first.c_str());
                pushSnippet(sql);
                return ECSqlStatus::Success;

            case CastExp::SpecialTarget::Guid:
                if (isParameter)
                    sql = first;
                else
                    sql.Sprintf(SQLFUNC_ECSqlCast "_guid(%s)", first.c_str());
                pushSnippet(sql);
                return ECSqlStatus::Success;

            default:
                break;
        }

    const bool isDateOnlyTarget = targetType.IsDateTime() && targetType.GetDateTimeInfo().IsValid() && targetType.GetDateTimeInfo().GetComponent() == DateTime::Component::Date;
    // Enum parameters still need membership validation and DATE parameters truncation after binding.
    if (isParameter && !targetType.IsEnum() && !isDateOnlyTarget)
        return passThrough();

    BeAssert(targetType.IsPrimitive());
    const PrimitiveType targetPrimType = targetType.GetPrimitiveType();
    ECEnumerationCP targetEnum = targetType.GetEnumerationType();

    if (targetPrimType == PRIMITIVETYPE_String && targetEnum == nullptr)
        {
        stat = PrepareCastExpToString(sql, ctx, exp, operandSnippets);
        if (!stat.IsSuccess())
            return stat;

        pushSnippet(sql);
        return ECSqlStatus::Success;
        }

    if (sourceType.IsNavigation())
        {
        BeAssert(targetPrimType == PRIMITIVETYPE_Long);
        pushSnippet(first);
        return ECSqlStatus::Success;
        }

    if (targetType.IsPoint())
        {
        if (sourceType.IsPoint())
            return passThrough();

        BeAssert(sourceType.IsString());
        const int dims = targetPrimType == PRIMITIVETYPE_Point2d ? 2 : 3;
        for (int i = 0; i < dims; i++)
            {
            sql.Sprintf(SQLFUNC_ECSqlCast "_text_pt(%s,%d,%d)", first.c_str(), i, dims);
            pushSnippet(sql);
            }
        return ECSqlStatus::Success;
        }

    if (targetEnum != nullptr)
        {
        if (sourceType == targetType && !isParameter)
            return passThrough();

        if (!targetEnum->GetIsStrict())
            {
            if (SUCCESS != PrepareCastExpForPrimitive(sql, targetPrimType, first))
                return ECSqlStatus::Error;

            pushSnippet(sql);
            return ECSqlStatus::Success;
            }

        // integer enums validate the original value so that e.g. 'abc' or 1.7 do not match after a lossy integer conversion
        Utf8String operand;
        if (targetPrimType == PRIMITIVETYPE_Integer)
            operand = first;
        else if (SUCCESS != PrepareCastExpForPrimitive(operand, targetPrimType, first))
            return ECSqlStatus::Error;

        // a single JSON array argument, as enumerations can have more enumerators than SQLite allows function arguments
        rapidjson::StringBuffer enumerators;
        rapidjson::Writer<rapidjson::StringBuffer> writer(enumerators);
        writer.StartArray();
        for (ECEnumeratorCP enumerator : targetEnum->GetEnumerators())
            {
            if (enumerator->IsInteger())
                writer.Int(enumerator->GetInteger());
            else
                writer.String(enumerator->GetString().c_str(), (rapidjson::SizeType) enumerator->GetString().size());
            }
        writer.EndArray();

        sql.Sprintf(SQLFUNC_ECSqlCast "_enum(%s,'%s')", operand.c_str(), LiteralValueExp::EscapeStringLiteral(enumerators.GetString()).c_str());
        pushSnippet(sql);
        return ECSqlStatus::Success;
        }

    if (targetPrimType == PRIMITIVETYPE_Boolean && sourceType.IsString())
        sql.Sprintf(SQLFUNC_ECSqlCast "_text_bool(%s)", first.c_str());
    else if (targetPrimType == PRIMITIVETYPE_DateTime && sourceType.IsString())
        sql.Sprintf(SQLFUNC_ECSqlCast "_text_dt(%s)", first.c_str());
    else if (sourceType.IsPrimitive() && !sourceType.IsEnum() && sourceType.GetPrimitiveType() == targetPrimType && !NeedsNumericStorageCast(targetPrimType))
        sql = first;
    else if (SUCCESS != PrepareCastExpForPrimitive(sql, targetPrimType, first))
        return ECSqlStatus::Error;

    // DATE drops the time of day: the julian day of the preceding midnight
    if (isDateOnlyTarget)
        sql = Utf8PrintfString("(floor(%s - 0.5) + 0.5)", sql.c_str());

    pushSnippet(sql);
    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareNullCastExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, CastExp const& nullCastExp)
    {
    int sqliteSnippetCount = 0;
    ECSqlTypeInfo const& castTargetTypeInfo = nullCastExp.GetTypeInfo();
    if (castTargetTypeInfo.IsPrimitive())
        {
        switch (castTargetTypeInfo.GetPrimitiveType())
            {
                case PRIMITIVETYPE_Point2d:
                    sqliteSnippetCount = 2;
                    break;

                case PRIMITIVETYPE_Point3d:
                    sqliteSnippetCount = 3;
                    break;

                default:
                    sqliteSnippetCount = 1;
                    break;
            }
        }
    else if (castTargetTypeInfo.IsStruct())
        {
        std::function<void(int& colCount, ECStructClassCR structType)> countColumns;
        countColumns = [&countColumns] (int& colCount, ECStructClassCR structType)
            {
            for (ECPropertyCP prop : structType.GetProperties(true))
                {
                if (prop->GetIsPrimitive())
                    {
                    switch (prop->GetAsPrimitiveProperty()->GetType())
                        {
                            case PRIMITIVETYPE_Point2d:
                                colCount += 2;
                                continue;

                            case PRIMITIVETYPE_Point3d:
                                colCount += 3;
                                continue;

                            default:
                                colCount++;
                                continue;
                        }
                    }

                if (prop->GetIsStruct())
                    {
                    countColumns(colCount, prop->GetAsStructProperty()->GetType());
                    continue;
                    }

                colCount++;
                }
            };

        countColumns(sqliteSnippetCount, castTargetTypeInfo.GetStructType());
        }
    else //all other types are mapped to a single column
        sqliteSnippetCount = 1;

    for (int i = 0; i < sqliteSnippetCount; i++)
        {
        nativeSqlSnippets.push_back(NativeSqlBuilder("NULL"));
        }

    return ECSqlStatus::Success;
    }


//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
BentleyStatus ECSqlExpPreparer::PrepareCastExpForPrimitive(Utf8StringR sqlSnippet, ECN::PrimitiveType primTargetType, Utf8StringCR castOperandSnippet)
    {
    Utf8CP castFormat = nullptr;
    switch (primTargetType)
        {
            case PRIMITIVETYPE_Binary:
            case PRIMITIVETYPE_IGeometry:
                castFormat = "CAST(%s AS BLOB)";
                break;
            case PRIMITIVETYPE_Boolean:
                castFormat = "(%s <> 0)";
                break;
            case PRIMITIVETYPE_DateTime:
                castFormat = "CAST(%s AS TIMESTAMP)";
                break;
            case PRIMITIVETYPE_Double:
            case PRIMITIVETYPE_Point2d:
            case PRIMITIVETYPE_Point3d:
                castFormat = "CAST(%s AS REAL)";
                break;
            case PRIMITIVETYPE_Long:
            case PRIMITIVETYPE_Integer:
                castFormat = "CAST(%s AS INTEGER)";
                break;
            case PRIMITIVETYPE_String:
                castFormat = "CAST(%s AS TEXT)";
                break;
            default:
                BeAssert(false && "Unexpected cast target type during preparation");
                return ERROR;
        }

    sqlSnippet.Sprintf(castFormat, castOperandSnippet.c_str());
    return SUCCESS;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
bool ECSqlExpPreparer::IsNavPropRelECClassIdNeeded(const SingleSelectStatementExp& selectExp, const RangeClassRefExp& classRefExp, Utf8StringCR navPropAccessString)
    {
    Utf8PrintfString relClassIdAccessString("%s.%s", navPropAccessString.c_str(), ECDBSYS_PROP_NavPropRelECClassId);

    for (const auto propExp : selectExp.Find(Exp::Type::PropertyName, true))
        {
        const auto propNameExp = propExp->GetAsCP<PropertyNameExp>();
        if (propNameExp->IsPropertyRef() || propNameExp->IsVirtualProperty())
            continue;
        if (propNameExp->GetClassRefExp() != &classRefExp)
            continue;

        const auto propMap = propNameExp->GetPropertyMap();
        if (propMap == nullptr)
            continue;

        // The RelECClassId is referenced explicitly with the Navigation Property
        if (propMap->GetType() == PropertyMap::Type::NavigationRelECClassId && propMap->GetAccessString().EqualsIAscii(relClassIdAccessString.c_str()))
            return true;

        // The Navigation Property is used in its entirety, so RelECClassId must be present.
        if (propMap->GetType() == PropertyMap::Type::Navigation && propMap->GetAccessString().EqualsIAscii(navPropAccessString.c_str()))
            {
            auto parent = propNameExp->GetParent();
            while (parent != nullptr && 
                    parent->GetType() != Exp::Type::BinaryBoolean &&
                    parent->GetType() != Exp::Type::Selection &&
                    parent->GetType() != Exp::Type::Where &&
                    parent->GetType() != Exp::Type::SingleSelect)
                parent = parent->GetParent();

            if (parent != nullptr && parent->GetType() == Exp::Type::BinaryBoolean)
                {
                const auto& boolExp = parent->GetAs<BinaryBooleanExp>();
                // Check both operands. If either side is a parameter or a Navigation-typed expression, RelECClassId must be present.
                const auto lhsExp = boolExp.GetLeftOperand();
                const auto rhsExp = boolExp.GetRightOperand();

                auto needsRelClassId = [](const ComputedExp* operand)
                    {
                    if (operand == nullptr)
                        return false;
                    // Binder will provide both Id and RelECClassId
                    if (operand->IsParameterExp() || operand->Contains(Exp::Type::Parameter))
                        return true;
                    // A navigation operand will expand to include both Id and RelECClassId
                    return (operand->GetTypeInfo().GetKind() == ECSqlTypeInfo::Kind::Navigation);
                    };

                if (needsRelClassId(lhsExp) || needsRelClassId(rhsExp))
                    return true;
                }
            }
        }

    return false;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
void ECSqlExpPreparer::RemovePropertyRefs(ECSqlPrepareContext& ctx, ClassRefExp const& exp, ClassMap const& classMap)
    {
    SingleSelectStatementExp const* parentExp = exp.FindParent(Exp::Type::SingleSelect)->GetAsCP<SingleSelectStatementExp>();
    const std::vector<Exp const*> parentPropertyExps = parentExp->Find(Exp::Type::PropertyName, true /*recursive*/);

    ctx.GetSelectionOptionsR().Clear();
    for (auto& parentPropertyExp : parentPropertyExps)
        {
        PropertyNameExp const* propertyNameExp = parentPropertyExp->GetAsCP<PropertyNameExp>();
        if (propertyNameExp->IsPropertyRef())
            continue;
        if (propertyNameExp->IsVirtualProperty())
            continue;

        const RangeClassRefExp* classRefExp = propertyNameExp->GetClassRefExp();

        if (&exp != classRefExp)
            continue;

        const auto propMap = propertyNameExp->GetPropertyMap();
        if (propMap == nullptr)
            continue; //nothing to add to the selection options if the exp has no backing property map

        if (propMap->GetType() == PropertyMap::Type::Navigation && propertyNameExp->FindParent(Exp::Type::Selection) == nullptr)
            {
            // Only omit RelECClassId from the view if it is not actually needed anywhere in the query
            auto rangeClassRefExp = dynamic_cast<RangeClassRefExp const*>(&exp);
            if (rangeClassRefExp != nullptr && IsNavPropRelECClassIdNeeded(*parentExp, *rangeClassRefExp, propMap->GetAccessString()))
                ctx.GetSelectionOptionsR().AddProperty(*propMap);
            else
                ctx.GetSelectionOptionsR().AddProperty(propMap->GetAs<NavigationPropertyMap>().GetIdPropertyMap());
            }
        else
            ctx.GetSelectionOptionsR().AddProperty(*propMap);
        }
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareClassNameExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, ClassNameExp const& exp)
    {
    const ECSqlType currentScopeECSqlType = ctx.GetCurrentScope().GetECSqlType();
    ClassMap const& classMap = exp.GetInfo().GetMap();

    Policy policy = PolicyManager::GetPolicy(ClassIsValidInECSqlPolicyAssertion(classMap, currentScopeECSqlType, exp.GetPolymorphicInfo().IsPolymorphic()));
    if (!policy.IsSupported())
        {
        ctx.Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0511, "Invalid ECClass in ECSQL: %s", policy.GetNotSupportedMessage().c_str());
        return ECSqlStatus::InvalidECSql;
        }

    DbTable const* table = nullptr;
    switch (currentScopeECSqlType)
        {
            case ECSqlType::Select:
            {
            if (ctx.GetECDb().GetECSqlConfig().GetOptimizationOption(OptimizationOptions::OptimizeJoinForNestedSelectQuery))
            RemovePropertyRefs(ctx, exp, classMap);

            NativeSqlBuilder classViewSql;
            auto instanceProps = exp.GetInstancePropNames();
            if (SUCCESS != ViewGenerator::GenerateSelectFromViewSql(classViewSql, ctx, classMap, exp.GetPolymorphicInfo(), exp.DisqualifyPrimaryJoin(), exp.GetMemberFunctionCallExp(), &instanceProps, &exp))
                return ECSqlStatus::InvalidECSql;

            classViewSql.AppendSpace().AppendEscaped(exp.GetId());
            nativeSqlSnippets.push_back(classViewSql);
            return ECSqlStatus::Success;
            }

            case ECSqlType::Insert:
            {
            BeAssert(!exp.GetPolymorphicInfo().IsPolymorphic());
            SingleContextTableECSqlPreparedStatement& preparedStmt = ctx.GetPreparedStatement<SingleContextTableECSqlPreparedStatement>();
            table = &preparedStmt.GetContextTable();
            break;
            }

            case ECSqlType::Update:
            {
            SingleContextTableECSqlPreparedStatement& preparedStmt = ctx.GetPreparedStatement<SingleContextTableECSqlPreparedStatement>();
            table = &preparedStmt.GetContextTable();
            break;
            }

            case ECSqlType::Delete:
            {
            table = &classMap.GetPrimaryTable();
            break;
            }

            default:
                BeAssert(false);
                return ECSqlStatus::Error;
        }

    BeAssert(table != nullptr);
    BeAssert(table->GetType() != DbTable::Type::Virtual);
    NativeSqlBuilder nativeSqlSnippet;
    nativeSqlSnippet.AppendEscaped(table->GetName());
    nativeSqlSnippets.push_back(nativeSqlSnippet);
    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareClassRefExp(NativeSqlBuilder& nativeSqlSnippet, ECSqlPrepareContext& ctx, ClassRefExp const& exp)
    {
    NativeSqlBuilder::List singleItemSnippetList;
    auto stat = PrepareClassRefExp(singleItemSnippetList, ctx, exp);
    if (!stat.IsSuccess() || singleItemSnippetList.empty())
        return stat;

    if (singleItemSnippetList.size() != 1)
        {
        BeAssert(false && "PrepareClassRefExp (NativeSqlBuilder&) overload must not be called for delete and update statements.");
        return ECSqlStatus::Error;
        }

    nativeSqlSnippet.Append(singleItemSnippetList[0]);
    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareClassRefExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, ClassRefExp const& exp)
    {
    switch (exp.GetType())
        {
            case Exp::Type::ClassName:
                return PrepareClassNameExp(nativeSqlSnippets, ctx, exp.GetAs<ClassNameExp>());
            case Exp::Type::CrossJoin:
                return PrepareCrossJoinExp(ctx, exp.GetAs<CrossJoinExp>());
            case Exp::Type::ECRelationshipJoin:
                return PrepareRelationshipJoinExp(ctx, exp.GetAs<UsingRelationshipJoinExp>());
            case Exp::Type::NaturalJoin:
                return PrepareNaturalJoinExp(ctx, exp.GetAs<NaturalJoinExp>());
            case Exp::Type::QualifiedJoin:
                return PrepareQualifiedJoinExp(ctx, exp.GetAs<QualifiedJoinExp>());
            case Exp::Type::SubqueryRef:
                return PrepareSubqueryRefExp(ctx, exp.GetAs<SubqueryRefExp>());
            case Exp::Type::CommonTableBlockName:  {
                NativeSqlBuilder builder;
                auto& ctb = exp.GetAs<CommonTableBlockNameExp>();
                ECSqlStatus nameStatus = AppendUnquotedName(builder, ctx, ctb.GetName());
                if (!nameStatus.IsSuccess())
                    return nameStatus;
                // append alias to cte reference
                if (!ctb.GetAlias().empty()) {
                    nameStatus = AppendUnquotedName(builder.AppendSpace(), ctx, ctb.GetAlias());
                    if (!nameStatus.IsSuccess())
                        return nameStatus;
                }
                nativeSqlSnippets.push_back(builder);
                return ECSqlStatus::Success;
            }
            case Exp::Type::TableValuedFunction: {
                return PrepareTableValuedFunctionExp(nativeSqlSnippets, ctx, exp.GetAs<TableValuedFunctionExp>());
            }

        }

    BeAssert(false && "Unhandled ClassRef expression case");
    return ECSqlStatus::Error;
    }
//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareTableValuedFunctionExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, TableValuedFunctionExp const& exp) {
    // Gate on the resolved virtual class rather than the raw function name, so that an
    // application registered function that happens to be called 'Relations' is not affected.
    ECN::ECClassCP tvfClass = exp.GetClass();
    bool const isRelations = tvfClass != nullptr && tvfClass->GetName().EqualsIAscii("Relations")
        && tvfClass->GetSchema().GetName().EqualsIAscii("ECVLib");
    if (isRelations)
        {
        if (!QueryOptionExperimentalFeaturesEnabled(ctx.GetECDb(), exp))
            {
            ctx.Issues().ReportV(
                IssueSeverity::Error,
                IssueCategory::BusinessProperties,
                IssueType::ECSQL,
                ECDbIssueId::ECDb_0744,
                "ECVLib.Relations() is an experimental feature and is disabled by default. Enable it with: PRAGMA experimental_features_enabled=true or use ECSQLOPTIONS ENABLE_EXPERIMENTAL_FEATURES");
            return ECSqlStatus::InvalidECSql;
            }

        size_t const argCount = exp.GetFunctionExp()->GetChildrenCount();
        if (argCount < 2 || argCount > 3)
            {
            ctx.Issues().ReportV(
                IssueSeverity::Error,
                IssueCategory::BusinessProperties,
                IssueType::ECDbIssue,
                ECDbIssueId::ECDb_0749,
                "ECVLib.Relations() expects two or three arguments.");
            return ECSqlStatus::InvalidECSql;
            }
        }

    NativeSqlBuilder builder;
    ECSqlStatus nameStatus = AppendUnquotedName(builder, ctx, exp.GetFunctionExp()->GetFunctionName());
    if (!nameStatus.IsSuccess())
        return nameStatus;

    builder.AppendParenLeft();
    for (auto i =0; i < exp.GetFunctionExp()->GetChildrenCount(); ++i) {
        auto arg = exp.GetFunctionExp()->GetArgument(i);
        NativeSqlBuilder::List valueSnippets;
        ECSqlStatus stat = PrepareValueExp(valueSnippets, ctx, *arg);
        if (!stat.IsSuccess())
            return stat;

        if (valueSnippets.size() != 1 ){
            ctx.Issues().ReportV(
                IssueSeverity::Error,
                IssueCategory::BusinessProperties,
                IssueType::ECDbIssue,
                ECDbIssueId::ECDb_0512,
                "Invalid arg to %s.%s(): TableValuedFunction only accept primitive value expression.",
                exp.GetSchemaName().c_str(),
                exp.GetFunctionExp()->GetFunctionName().c_str()
            );
            return ECSqlStatus::InvalidECSql;
        }
        if (i > 0) {
            builder.AppendComma();
        }
        builder.Append(valueSnippets.front());
    }
    if (isRelations && QueryOptionNavRelClassIdFallback(exp))
        {
        if (exp.GetFunctionExp()->GetChildrenCount() == 2)
            builder.AppendComma().Append("'both'");
        builder.AppendComma().Append("1");
        }
    builder.AppendParenRight();
    if (!exp.GetAlias().empty()) {
        ECSqlStatus aliasStatus = AppendUnquotedName(builder.AppendSpace(), ctx, exp.GetAlias());
        if (!aliasStatus.IsSuccess())
            return aliasStatus;
    }
    nativeSqlSnippets.push_back(builder);
    return ECSqlStatus::Success;
}
//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareComputedExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, ComputedExp const& exp)
    {
    //all subclasses of BooleanExp are handled by PrepareBooleanExp
    BooleanExp const* booleanExp = dynamic_cast<BooleanExp const*> (&exp);
    if (booleanExp != nullptr)
        return PrepareBooleanExp(nativeSqlSnippets, ctx, *booleanExp);

    //all subclasses of ValueExp are handled by PrepareValueExp
    ValueExp const* valueExp = dynamic_cast<ValueExp const*> (&exp);
    if (valueExp != nullptr)
        return PrepareValueExp(nativeSqlSnippets, ctx, *valueExp);

    if (exp.GetType() == Exp::Type::ValueExpList)
        return PrepareValueExpListExp(nativeSqlSnippets, ctx, exp.GetAs<ValueExpListExp>(), /* encloseInParentheses = */ true);

    BeAssert(false && "ECSqlPreparer::PrepareComputedExp: Unhandled ComputedExp subclass.");
    return ECSqlStatus::Error;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareEnumValueExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, EnumValueExp const& exp)
    {
    NativeSqlBuilder nativeSqlBuilder;

    if (exp.HasParentheses())
        nativeSqlBuilder.AppendParenLeft();

    ECEnumeratorCR enumerator = exp.GetEnumerator();
    if (enumerator.IsInteger())
        nativeSqlBuilder.AppendFormatted("%" PRId32, enumerator.GetInteger());
    else if (enumerator.IsString())
        nativeSqlBuilder.AppendQuoted(LiteralValueExp::EscapeStringLiteral(enumerator.GetString()).c_str());
    else
        {
        ctx.Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0513,
            "Unsupported ECEnumeration %s. Only integer and string enumerations are supported.", enumerator.GetEnumeration().GetFullName().c_str());
        return ECSqlStatus::InvalidECSql;
        }

    if (exp.HasParentheses())
        nativeSqlBuilder.AppendParenRight();

    nativeSqlSnippets.push_back(nativeSqlBuilder);
    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareLiteralValueExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, LiteralValueExp const& exp)
    {
    NativeSqlBuilder nativeSqlBuilder;
    ECSqlTypeInfo const& typeInfo = exp.GetTypeInfo();
    if (typeInfo.IsNull())
        {
        // BeAssert(false && "NULL exp should never be called indirectly but always in context of its RHS exp");
        return PrepareNullExp(nativeSqlSnippets, ctx, exp, 1);
        }

    Utf8StringCR expRawValue = exp.GetRawValue();

    if (exp.HasParentheses())
        nativeSqlBuilder.AppendParenLeft();

    if (typeInfo.IsPrimitive())
        {
        switch (typeInfo.GetPrimitiveType())
            {
                case PRIMITIVETYPE_Boolean:
                {
                ECValue val;
                if (SUCCESS != exp.TryParse(val))
                    {
                    ctx.Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0514, "Invalid boolean literal in expression '%s'", exp.ToECSql().c_str());
                    return ECSqlStatus::InvalidECSql;
                    }

                Utf8CP nativeSqlBooleanVal = val.GetBoolean() ? SQLVAL_True : SQLVAL_False;
                nativeSqlBuilder.Append(nativeSqlBooleanVal);
                break;
                }

                case PRIMITIVETYPE_DateTime:
                {
                nativeSqlBuilder.Append("JULIANDAY(").AppendQuoted(expRawValue.c_str()).AppendParenRight();
                break;
                }

                case PRIMITIVETYPE_String:
                    nativeSqlBuilder.AppendQuoted(LiteralValueExp::EscapeStringLiteral(expRawValue).c_str());
                    break;

                default:
                    nativeSqlBuilder.Append(expRawValue.c_str());
                    break;
            }
        }
    else
        nativeSqlBuilder.Append(expRawValue.c_str());

    if (exp.HasParentheses())
        nativeSqlBuilder.AppendParenRight();

    nativeSqlSnippets.push_back(nativeSqlBuilder);
    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+--------
//static
ECSqlStatus ECSqlExpPreparer::PrepareNullExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, ComputedExp const& exp, size_t targetExpNativeSqlSnippetCount)
    {
    if (targetExpNativeSqlSnippetCount == 0)
        {
        BeAssert(false && "NULL expression could not be translated into SQLite SQL. Target operand yielded empty SQLite SQL expression.");
        return ECSqlStatus::Error;
        }

    for (size_t i = 0; i < targetExpNativeSqlSnippetCount; i++)
        {
        if (exp.HasParentheses())
            nativeSqlSnippets.push_back(NativeSqlBuilder("(NULL)"));
        else
            nativeSqlSnippets.push_back(NativeSqlBuilder("NULL"));
        }

    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareCrossJoinExp(ECSqlPrepareContext& ctx, CrossJoinExp const& exp)
    {
    NativeSqlBuilder& sqlBuilder = ctx.GetSqlBuilder();
    ECSqlStatus r = PrepareClassRefExp(sqlBuilder, ctx, exp.GetFromClassRef());
    if (!r.IsSuccess())
        return r;

    sqlBuilder.Append(" CROSS JOIN ");

    r = PrepareClassRefExp(sqlBuilder, ctx, exp.GetToClassRef());
    if (!r.IsSuccess())
        return r;

    if (exp.GetJoinCondition() != nullptr)
        {
        JoinConditionExp const& joinCondition = *exp.GetJoinCondition();
        sqlBuilder.Append(" ON ");

        NativeSqlBuilder::List sqlSnippets;
        r = PrepareBooleanExp(sqlSnippets, ctx, *joinCondition.GetSearchCondition());
        if (!r.IsSuccess())
            return r;

        bool isFirstSnippet = true;
        for (NativeSqlBuilder const& sqlSnippet : sqlSnippets)
            {
            if (!isFirstSnippet)
                sqlBuilder.Append("AND ");

            sqlBuilder.Append(sqlSnippet).AppendSpace();
            isFirstSnippet = false;
            }
        }

    return ECSqlStatus::Success;
    }


//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareFromExp(ECSqlPrepareContext& ctx, FromExp const& fromClause)
    {
    NativeSqlBuilder& sqlGenerator = ctx.GetSqlBuilder();

    sqlGenerator.Append("FROM ");
    bool isFirstItem = true;
    for (Exp const* classRefExp : fromClause.GetChildren())
        {
        if (!isFirstItem)
            sqlGenerator.AppendComma();

        ECSqlStatus status = PrepareClassRefExp(sqlGenerator, ctx, classRefExp->GetAs<ClassRefExp>());
        if (!status.IsSuccess())
            return status;

        isFirstItem = false;
        }

    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareGroupByExp(ECSqlPrepareContext& ctx, GroupByExp const& exp)
    {
    ctx.GetSqlBuilder().Append(" GROUP BY ");

    NativeSqlBuilder::List groupingValuesSnippetList;
    const ECSqlStatus stat = PrepareValueExpListExp(groupingValuesSnippetList, ctx, *exp.GetGroupingValueListExp(), /* encloseInParentheses = */ false);
    if (!stat.IsSuccess())
        return stat;

    ctx.GetSqlBuilder().Append(groupingValuesSnippetList);
    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareHavingExp(ECSqlPrepareContext& ctx, HavingExp const& exp)
    {
    ctx.GetSqlBuilder().Append(" HAVING ");
    return PrepareSearchConditionExp(ctx.GetSqlBuilder(), ctx, *exp.GetSearchConditionExp());
    }



//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+--------
//static
ECSqlStatus ECSqlExpPreparer::PrepareLikeRhsValueExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, LikeRhsValueExp const& exp)
    {
    ECSqlStatus prepStat = PrepareValueExp(nativeSqlSnippets, ctx, *exp.GetRhsExp());
    if (!prepStat.IsSuccess())
        return prepStat;

    if (nativeSqlSnippets.size() != 1)
        {
        //This is a programmer error as the parse step should already check that the like expression is of string type
        BeAssert(false && "LIKE RHS expression is expected to result in a single SQLite SQL snippet as LIKE only works with string operands.");
        return ECSqlStatus::Error;
        }

    if (exp.HasEscapeExp())
        {
        NativeSqlBuilder::List escapeExpSqlSnippets;
        ECSqlStatus stat = PrepareValueExp(escapeExpSqlSnippets, ctx, *exp.GetEscapeExp());
        if (!stat.IsSuccess())
            return stat;

        if (escapeExpSqlSnippets.size() != 1)
            {
            ctx.Issues().Report(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0516,
                "Invalid type in LIKE ESCAPE expression. ESCAPE only works with a string value.");
            return ECSqlStatus::InvalidECSql;
            }

        NativeSqlBuilder& builder = nativeSqlSnippets[0];
        builder.Append(" ESCAPE ").Append(escapeExpSqlSnippets[0]);
        }

    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+--------
//static
ECSqlStatus ECSqlExpPreparer::PrepareLimitOffsetExp(ECSqlPrepareContext& ctx, LimitOffsetExp const& exp)
    {
    ctx.GetSqlBuilder().Append(" LIMIT ");

    NativeSqlBuilder::List sqlSnippets;
    ECSqlStatus stat = PrepareValueExp(sqlSnippets, ctx, *exp.GetLimitExp());
    if (!stat.IsSuccess())
        return stat;

    ctx.GetSqlBuilder().Append(sqlSnippets[0]);

    if (exp.HasOffset())
        {
        ctx.GetSqlBuilder().Append(" OFFSET ");
        sqlSnippets.clear();
        stat = PrepareValueExp(sqlSnippets, ctx, *exp.GetOffsetExp());
        if (!stat.IsSuccess())
            return stat;

        ctx.GetSqlBuilder().Append(sqlSnippets[0]);
        }

    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareNaturalJoinExp(ECSqlPrepareContext& ctx, NaturalJoinExp const& exp)
    {
    ctx.Issues().Report(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0517, "Natural join expression not yet supported.");
    return ECSqlStatus::InvalidECSql;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareOrderByExp(ECSqlPrepareContext& ctx, OrderByExp const& exp)
    {
    ctx.PushScope(exp);

    NativeSqlBuilder orderBySqlBuilder;
    ECSqlStatus status = PrepareOrderByExp(orderBySqlBuilder, ctx, exp);
    if (!status.IsSuccess())
        return status;

    if (!orderBySqlBuilder.IsEmpty())
        ctx.GetSqlBuilder().Append(orderBySqlBuilder);

    ctx.PopScope();
    return ECSqlStatus::Success;
    }

ECSqlStatus ECSqlExpPreparer::PrepareOrderByExp(NativeSqlBuilder& nativeSqlBuilder, ECSqlPrepareContext& ctx, OrderByExp const& exp)
    {
    NativeSqlBuilder orderBySqlBuilder;
    bool isFirstSpec = true;
    for (Exp const* child : exp.GetChildren())
        {
        OrderBySpecExp const& specification = child->GetAs<OrderBySpecExp>();

        ComputedExp const* sortExp = specification.GetSortExpression();
        NativeSqlBuilder::List sqlSnippets;
        bool isPredicate = dynamic_cast<BooleanExp const*>(sortExp) != nullptr;
        //can validly return empty snippets (e.g. if prop ref maps to virtual column
        _Analysis_assume_(sortExp != nullptr);
        ECSqlStatus r = PrepareComputedExp(sqlSnippets, ctx, *sortExp);
        if (!r.IsSuccess())
            return r;

        bool isFirstSnippet = true;
        for (NativeSqlBuilder const& sqlSnippet : sqlSnippets)
            {
            if (!isFirstSpec)
                {
                if (!isFirstSnippet && isPredicate)
                    orderBySqlBuilder.Append(" AND ");
                else
                    orderBySqlBuilder.AppendComma();
                }

            orderBySqlBuilder.Append(sqlSnippet);
            switch (specification.GetSortDirection())
                {
                    case OrderBySpecExp::SortDirection::Ascending:
                    {
                    orderBySqlBuilder.Append(" ASC");
                    break;
                    }
                    case OrderBySpecExp::SortDirection::Descending:
                    {
                    orderBySqlBuilder.Append(" DESC");
                    break;
                    }
                    case OrderBySpecExp::SortDirection::NotSpecified:
                        break; //default direction is ASCENDING
                }
            switch (specification.GetNullsOrder())
                {
                    case OrderBySpecExp::NullsOrder::First:
                        orderBySqlBuilder.Append(" NULLS FIRST");
                        break;

                    case OrderBySpecExp::NullsOrder::Last:
                        orderBySqlBuilder.Append(" NULLS LAST");
                        break;
                    case OrderBySpecExp::NullsOrder::NotSpecified:
                        break; //default direction is ASCENDING
                }
            isFirstSnippet = false;
            isFirstSpec = false; //needs to be inside the inner loop so that empty sqlSnippets are handled correctly
            }
        }

    if (!orderBySqlBuilder.IsEmpty())
        nativeSqlBuilder.Append("ORDER BY ").Append(orderBySqlBuilder);

    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareParameterExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, ParameterExp const& exp)
    {
    BeAssert(exp.GetTypeInfo().GetKind() != ECSqlTypeInfo::Kind::Unset);

    BeAssert((ctx.GetPreparedStatement().GetType() != ECSqlType::Insert && ctx.GetPreparedStatement().GetType() != ECSqlType::Update) || exp.IsNamedParameter() && "For INSERT and UPDATE parameters ECDb converts all params to named ones");

    ECSqlParameterMap& ecsqlParameterMap = ctx.GetPreparedStatement().GetParameterMapR();
    ECSqlBinder* binder = nullptr;
    const bool binderAlreadyExists = exp.IsNamedParameter() && ecsqlParameterMap.TryGetBinder(binder, exp.GetParameterName());
    if (!binderAlreadyExists)
        {
        binder = ecsqlParameterMap.AddBinder(ctx, exp);
        if (binder == nullptr)
            return ECSqlStatus::Error;
        }

    for (Utf8StringCR sqlParamName : binder->GetMappedSqlParameterNames())
        {
        NativeSqlBuilder parameterBuilder;
        if (exp.HasParentheses())
            parameterBuilder.AppendParenLeft();

        parameterBuilder.Append(sqlParamName.c_str());

        if (exp.HasParentheses())
            parameterBuilder.AppendParenRight();

        nativeSqlSnippets.push_back(parameterBuilder);
        }

    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareQualifiedJoinExp(ECSqlPrepareContext& ctx, QualifiedJoinExp const& exp)
    {
    NativeSqlBuilder& sqlBuilder = ctx.GetSqlBuilder();
    ECSqlStatus r = PrepareClassRefExp(sqlBuilder, ctx, exp.GetFromClassRef());
    if (!r.IsSuccess())
        return r;

    switch (exp.GetJoinType())
        {
            case ECSqlJoinType::InnerJoin:
            {
            sqlBuilder.Append(" INNER JOIN ");
            break;
            };
            case ECSqlJoinType::LeftOuterJoin:
            {
            sqlBuilder.Append(" LEFT OUTER JOIN ");
            break;
            }
            case ECSqlJoinType::RightOuterJoin:
            {
            sqlBuilder.Append(" RIGHT OUTER JOIN ");
            break;
            }
            case ECSqlJoinType::FullOuterJoin:
            {
            sqlBuilder.Append(" FULL OUTER JOIN ");
            break;
            }
        }

    r = PrepareClassRefExp(sqlBuilder, ctx, exp.GetToClassRef());
    if (!r.IsSuccess())
        return r;

    if (exp.GetJoinSpec()->GetType() == Exp::Type::JoinCondition)
        {
        JoinConditionExp const& joinCondition = exp.GetJoinSpec()->GetAs<JoinConditionExp>();
        sqlBuilder.Append(" ON ");

        NativeSqlBuilder::List sqlSnippets;
        r = PrepareBooleanExp(sqlSnippets, ctx, *joinCondition.GetSearchCondition());
        if (!r.IsSuccess())
            return r;

        bool isFirstSnippet = true;
        for (NativeSqlBuilder const& sqlSnippet : sqlSnippets)
            {
            if (!isFirstSnippet)
                sqlBuilder.Append("AND ");

            sqlBuilder.Append(sqlSnippet).AppendSpace();
            isFirstSnippet = false;
            }

        return ECSqlStatus::Success;
        }
    else if (exp.GetJoinSpec()->GetType() == Exp::Type::NamedPropertiesJoin)
        {
        ctx.Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0520, "JOIN <class/subquery> USING (property,...) is not supported yet.");
        return ECSqlStatus::InvalidECSql;
        }

    BeAssert(false && "Invalid case");
    return ECSqlStatus::Error;
    }


//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareQueryExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, QueryExp const& exp)
    {
    ctx.Issues().Report(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0521, "Query expression not yet supported.");
    return ECSqlStatus::InvalidECSql;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareRelationshipJoinExp(ECSqlPrepareContext& ctx, UsingRelationshipJoinExp const& exp)
    {
    // (from) INNER JOIN (to) ON (from.ECInstanceId = to.ECInstanceId)
    // (from) INNER JOIN (view) ON view.SourceECInstanceId = from.ECInstanceId INNER JOIN to ON view.TargetECInstanceId=to.ECInstanceId

    ECSqlStatus r;

    NativeSqlBuilder& sql = ctx.GetSqlBuilder();

    auto rc = PrepareClassRefExp(sql, ctx, exp.GetFromClassRef());
    if (!rc.IsSuccess())
        return r;

    sql.Append(" INNER JOIN ");

    rc = PrepareClassRefExp(sql, ctx, exp.GetRelationshipClassNameExp());
    if (!rc.IsSuccess())
        return r;

    sql.Append(" ON ");
    NativeSqlBuilder::List fromNativeSqlSnippets;
    rc = PrepareBinaryBooleanExp(fromNativeSqlSnippets, ctx, *exp.GetFromSpecExp());
    if (!rc.IsSuccess())
        return r;

    sql.Append(fromNativeSqlSnippets.front());

    sql.Append(" INNER JOIN ");

    rc = PrepareClassRefExp(sql, ctx, exp.GetToClassRef());
    if (!rc.IsSuccess())
        return r;

    sql.Append(" ON ");

    NativeSqlBuilder::List toNativeSqlSnippets;
    rc = PrepareBinaryBooleanExp(toNativeSqlSnippets, ctx, *exp.GetToSpecExp());
    if (!rc.IsSuccess())
        return r;

    sql.Append(toNativeSqlSnippets.front());

    return ECSqlStatus::Success;
    }



//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareFunctionCallExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, FunctionCallExp const& exp)
    {
    Utf8StringCR functionName = exp.GetSqliteFunctionName();
    ECSqlStatus nameStatus = ValidateUnquotedName(ctx, functionName);
    if (!nameStatus.IsSuccess())
        return nameStatus;

    // These SQLite helpers cross the SQL/process boundary and must not be exposed through ECSQL.
    if (functionName.EqualsIAscii("sha3_query") || functionName.EqualsIAscii("fts3_tokenizer")) {
        ctx.Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0524,
            "Failed to prepare function with name '%s': Function is not supported in ECSQL.", functionName.c_str());
        return ECSqlStatus::InvalidECSql;
    }
    if (functionName.StartsWithIAscii(SQLFUNC_ECSqlCast)) {
        ctx.Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0524,
            "Failed to prepare function with name '%s': Function is internal to ECDb and is not supported in ECSQL.", functionName.c_str());
        return ECSqlStatus::InvalidECSql;
    }
    if (ctx.GetECDb().GetECSqlConfig().GetDisableFunctions().Exists(functionName)) {
        ctx.Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0524,
            "Failed to prepare function with name '%s': Function is disabled by application.", functionName.c_str());
        return ECSqlStatus::InvalidECSql;
    }
    NativeSqlBuilder nativeSql;
    if (exp.HasParentheses())
        nativeSql.AppendParenLeft();

    const bool isAnyOrSomeFunction = functionName.EqualsIAscii("any") || functionName.EqualsIAscii("some");
    const bool isEveryFunction = !isAnyOrSomeFunction && functionName.EqualsIAscii("every");
    const bool isAnyEveryOrSomeFunction = isAnyOrSomeFunction || isEveryFunction;
    const bool isCurrentDateTimeFunction = functionName.EqualsIAscii(FunctionCallExp::CURRENT_DATE()) || functionName.EqualsIAscii(FunctionCallExp::CURRENT_TIMESTAMP()) || functionName.EqualsIAscii(FunctionCallExp::CURRENT_TIME());
    if (isAnyEveryOrSomeFunction)
        {
        BeAssert(exp.GetChildrenCount() == 1 && "ANY, SOME, EVERY functions expect a single arg");

        //ANY, EVERY, SOME is not directly supported by SQLite. But they can be expressed by standard functions
        //ANY,SOME: checks whether at least one row in the specified BOOLEAN column is TRUE -> MAX(Col) <> 0
        //EVERY: checks whether all rows in the specified BOOLEAN column are TRUE -> MIN(Col) <> 0
        nativeSql.Append(isEveryFunction ? "MIN" : "MAX");
        }
    else if (isCurrentDateTimeFunction)
        {
        BeAssert(exp.IsGetter() && "CURRENT_DATE, CURRENT_TIMESTAMP and CURRENT_TIME are expected to not have args and parentheses");
        //Note: CURRENT_TIMESTAMP in SQLite returns a UTC timestamp. ECSQL specifies CURRENT_TIMESTAMP as UTC, too,
        //so no conversion needed.
        nativeSql.Append("JULIANDAY(").Append(functionName).AppendParenRight();
        }
    else
        nativeSql.Append(functionName);

    if (!exp.IsGetter())
        {
        nativeSql.AppendParenLeft();

        if (exp.GetSetQuantifier() != SqlSetQuantifier::NotSpecified)
            nativeSql.Append(ExpHelper::ToSql(exp.GetSetQuantifier())).AppendSpace();

        NativeSqlBuilder::List argSqlSnippets;
        ECSqlStatus stat = PrepareFunctionArgList(argSqlSnippets, ctx, exp);
        if (stat != ECSqlStatus::Success)
            return stat;

        nativeSql.Append(argSqlSnippets, ",");

        if (isAnyEveryOrSomeFunction)
            {
            BeAssert(argSqlSnippets.size() == 1);
            nativeSql.Append(" <> 0");
            }

        nativeSql.AppendParenRight(); //function arg list parent
        }

    if (exp.HasParentheses())
        nativeSql.AppendParenRight();

    nativeSqlSnippets.push_back(nativeSql);
    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareFunctionArgList(NativeSqlBuilder::List& argSqlSnippets, ECSqlPrepareContext& ctx, ValueExp const& functionCallExp)
    {
    if (functionCallExp.GetType() != Exp::Type::FunctionCall && functionCallExp.GetType() != Exp::Type::MemberFunctionCall)
        {
        BeAssert(false && "May not call PrepareFunctionArgList on an expression which is neither a FunctionCallExp nor a MemberFunctionCallExp");
        return ECSqlStatus::InvalidECSql;
        }

    for (Exp const* childExp : functionCallExp.GetChildren())
        {
        ValueExp const& argExp = childExp->GetAs<ValueExp>();

        NativeSqlBuilder::List nativeSqlArgumentList;
        ECSqlStatus status;
        if (!argExp.IsParameterExp() && argExp.GetTypeInfo().IsNull())
            {
            //for functions we only support args of single column primitive types so far, therefore an ECSQL NULL
            //always means a single SQLite NULL
            status = PrepareNullExp(nativeSqlArgumentList, ctx, argExp, 1);
            }
        else
            status = PrepareValueExp(nativeSqlArgumentList, ctx, argExp);

        if (!status.IsSuccess())
            return status;

        if (nativeSqlArgumentList.size() != 1)
            {
            ctx.Issues().ReportV(
                IssueSeverity::Error,
                IssueCategory::BusinessProperties,
                IssueType::ECSQL,
                ECDbIssueId::ECDb_0525,
                "Failed to prepare function expression '%s': Functions in ECSQL can only accept primitive scalar arguments (i.e. excluding Point2d/Point3d).",
                functionCallExp.ToECSql().c_str()
            );
            return ECSqlStatus::InvalidECSql;
            }

        argSqlSnippets.push_back(nativeSqlArgumentList[0]);
        }

    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareSearchConditionExp(NativeSqlBuilder& nativeSqlBuilder, ECSqlPrepareContext& ctx, BooleanExp const& searchConditionExp)
    {
    NativeSqlBuilder::List sqlSnippets;
    const ECSqlStatus stat = PrepareBooleanExp(sqlSnippets, ctx, searchConditionExp);
    if (!stat.IsSuccess())
        return stat;

    //If the top level search condition has an OR we wrap the entire exp in parentheses to ensure
    //precedence for the case where a system expression is added to the where clause.
    bool wrapInParens = false;
    if (searchConditionExp.GetType() == Exp::Type::BinaryBoolean)
        {
        if (searchConditionExp.GetAs<BinaryBooleanExp>().GetOperator() == BooleanSqlOperator::Or)
            wrapInParens = true;
        }

    if (wrapInParens)
        nativeSqlBuilder.AppendParenLeft();

    nativeSqlBuilder.Append(sqlSnippets, " AND ");

    if (wrapInParens)
        nativeSqlBuilder.AppendParenRight();

    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareSubqueryExp(ECSqlPrepareContext& ctx, SubqueryExp const& exp)
    {
    ctx.GetSqlBuilder().AppendParenLeft();
    SelectStatementExp const* selectSubquery =  exp.GetQuery<SelectStatementExp>();
    if(selectSubquery != nullptr)
        {
        ECSqlStatus stat = ECSqlSelectPreparer::Prepare(ctx, *selectSubquery);
        if (!stat.IsSuccess())
            return stat;
        ctx.GetSqlBuilder().AppendParenRight();
        return stat;
        }
    CommonTableExp const* cteSubquery =  exp.GetQuery<CommonTableExp>();
    if(cteSubquery != nullptr)
    {
        ECSqlStatus stat = ECSqlSelectPreparer::Prepare(ctx, *cteSubquery);
        if (!stat.IsSuccess())
            return stat;
        ctx.GetSqlBuilder().AppendParenRight();
        return stat;
    }
    BeAssert(false && "ECSqlExpPreparer::PrepareSubqueryExp> SubqueryExp must have a child of type either SelectStatementExp or CommonTableExp.");
    return ECSqlStatus::Error;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareSubqueryRefExp(ECSqlPrepareContext& ctx, SubqueryRefExp const& exp)
    {
    ECSqlStatus status = PrepareSubqueryExp(ctx, *exp.GetSubquery());
    if (!status.IsSuccess())
        return status;

    if (!exp.GetAlias().empty())
        ctx.GetSqlBuilder().AppendSpace().AppendEscaped(exp.GetAlias().c_str());

    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareSubqueryTestExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, SubqueryTestExp const& exp)
    {
    if (exp.GetOperator() == SubqueryTestOperator::Unique)
        {
        ctx.Issues().ReportV(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0526, "UNIQUE (subquery) expression not supported.");
        return ECSqlStatus::InvalidECSql;
        }
    NativeSqlBuilder nativeSqlBuilder;
    nativeSqlBuilder.Append("EXISTS");
    nativeSqlBuilder.AppendParenLeft();
    ctx.GetSqlBuilder().Push();
    SelectStatementExp const* selectSubquery =  exp.GetSubquery()->GetQuery<SelectStatementExp>();
    if(selectSubquery != nullptr){
        ECSqlStatus status = ECSqlSelectPreparer::Prepare(ctx, *selectSubquery);
        if (!status.IsSuccess())
            return status;
        nativeSqlBuilder.Append(ctx.GetSqlBuilder().Pop());
        nativeSqlBuilder.AppendParenRight();
        nativeSqlSnippets.push_back(nativeSqlBuilder);
        return ECSqlStatus::Success;
    }
    CommonTableExp const* cteSubquery =  exp.GetSubquery()->GetQuery<CommonTableExp>();
    if(cteSubquery != nullptr){
        ECSqlStatus status = ECSqlSelectPreparer::Prepare(ctx, *cteSubquery);
        if (!status.IsSuccess())
            return status;
        nativeSqlBuilder.Append(ctx.GetSqlBuilder().Pop());
        nativeSqlBuilder.AppendParenRight();
        nativeSqlSnippets.push_back(nativeSqlBuilder);
        return ECSqlStatus::Success;
    }
    BeAssert(false && "ECSqlExpPreparer::PrepareSubqueryTestExp> SubqueryExp must have a child of type either SelectStatementExp or CommonTableExp.");
    return ECSqlStatus::Error;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareSubqueryValueExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, SubqueryValueExp const& exp)
    {
    ctx.GetSqlBuilder().Push();
    ECSqlStatus st = PrepareSubqueryExp(ctx, *exp.GetQuery());
    nativeSqlSnippets.push_back(NativeSqlBuilder(ctx.GetSqlBuilder().Pop()));
    return st;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareUnaryPredicateExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, UnaryPredicateExp const& exp)
    {
    return PrepareValueExp(nativeSqlSnippets, ctx, *exp.GetValueExp());
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareUnaryValueExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, UnaryValueExp const& exp)
    {
    NativeSqlBuilder::List unaryOperandSqlBuilders;
    ECSqlStatus status = PrepareValueExp(unaryOperandSqlBuilders, ctx, *exp.GetOperand());
    if (!status.IsSuccess())
        return status;

    BeAssert(unaryOperandSqlBuilders.size() <= 1 && "UnaryExp with Points and non-primitive types not supported yet.");

    for (NativeSqlBuilder const& unaryOperandSqlBuilder : unaryOperandSqlBuilders)
        {
        NativeSqlBuilder unaryExpBuilder;
        if (exp.HasParentheses())
            unaryExpBuilder.AppendParenLeft();

        unaryExpBuilder.Append(ExpHelper::ToSql(exp.GetOperator())).Append(unaryOperandSqlBuilder);

        if (exp.HasParentheses())
            unaryExpBuilder.AppendParenRight();

        nativeSqlSnippets.push_back(unaryExpBuilder);
        }

    return ECSqlStatus::Success;
    }
//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareIIFExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, IIFExp const& exp)
    {
    ECSqlStatus status;
    NativeSqlBuilder nativeBuilder;
    if (exp.HasParentheses())
        nativeBuilder.AppendParenLeft();

    auto whenExp = exp.When();
    NativeSqlBuilder::List whenSql;
        status = PrepareComputedExp(whenSql, ctx, *whenExp);
        if (status != ECSqlStatus::Success)
            return status;

    auto thenExp = exp.Then();
    NativeSqlBuilder::List thenSql;
    status = PrepareValueExp(thenSql, ctx, *thenExp);
    if (status != ECSqlStatus::Success)
        return status;

    auto elseExp = exp.Else();
    NativeSqlBuilder::List elseSql;
    status = PrepareValueExp(elseSql, ctx, *elseExp);
    if (status != ECSqlStatus::Success)
        return status;

    nativeBuilder.Append(" IIF ");
    nativeBuilder.AppendParenLeft();
    nativeBuilder.Append(whenSql);
    nativeBuilder.AppendComma();
    nativeBuilder.Append(thenSql);
    nativeBuilder.AppendComma();
    nativeBuilder.Append(elseSql);
    nativeBuilder.AppendParenRight();

    if (exp.HasParentheses())
        nativeBuilder.AppendParenRight();

    nativeSqlSnippets.push_back(nativeBuilder);
    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareCaseExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, SearchCaseValueExp const& exp)
    {
    ECSqlStatus status;
    NativeSqlBuilder nativeBuilder;
    if (exp.HasParentheses())
        nativeBuilder.AppendParenLeft();

    nativeBuilder.Append(" CASE ");
    for (auto whenThenExp : exp.WhenList())
        {
        nativeBuilder.Append(" WHEN ");
        auto whenExp = whenThenExp->When();
        NativeSqlBuilder::List whenSql;
        status = PrepareComputedExp(whenSql, ctx, *whenExp);
        if (status != ECSqlStatus::Success)
            return status;

        nativeBuilder.Append(whenSql);
        nativeBuilder.Append(" THEN ");
        auto thenExp = whenThenExp->Then();
        NativeSqlBuilder::List thenSql;
        status = PrepareValueExp(thenSql, ctx, *thenExp);
        if (status != ECSqlStatus::Success)
            return status;

        nativeBuilder.Append(thenSql);
        }

    if (auto elseExp = exp.Else())
        {
        nativeBuilder.Append(" ELSE ");
        NativeSqlBuilder::List elseSql;
        status = PrepareValueExp(elseSql, ctx, *elseExp);
        if (status != ECSqlStatus::Success)
            return status;
        nativeBuilder.Append(elseSql);
        }
    nativeBuilder.Append(" END ");

    if (exp.HasParentheses())
        nativeBuilder.AppendParenRight();

    nativeSqlSnippets.push_back(nativeBuilder);
    return ECSqlStatus::Success;
    }
//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static`
ECSqlStatus ECSqlExpPreparer::PrepareTypeListExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, TypeListExp const& exp)
    {
    ECSqlStatus status;
    NativeSqlBuilder nativeBuilder;
    NativeSqlBuilder::List polyList;
    NativeSqlBuilder::List exactList;
    if (exp.HasParentheses())
        nativeBuilder.AppendParenLeft();

    auto classNames = exp.ClassNames();
    auto it = classNames.begin();
    while(it != classNames.end())
        {
        auto const& srcClass = (*it)->GetInfo().GetMap().GetClass();
        auto const isSrcPoly = (*it)->GetPolymorphicInfo().IsPolymorphic();
        bool found = false;
        for (auto cn : classNames)
            {
            auto const isTargPoly = cn->GetPolymorphicInfo().IsPolymorphic();
            auto const& targClass = cn->GetInfo().GetMap().GetClass();
            if (cn != (*it))
                {
                if (isTargPoly) // remove poly
                    {
                    if (srcClass.Is(&targClass))
                        found = true;
                    }
                else  // duplicate ONLY is removed
                    {
                    if (!isSrcPoly && srcClass.GetId() == targClass.GetId())
                        found = true;
                    }
                }
            }
            if (found)
                it = classNames.erase(it);
            else
                ++it;
        }

    // create coma seperated hex string of exact ids.
    for (auto classNameExp : classNames)
        {
        if (classNameExp->GetPolymorphicInfo().IsPolymorphic())
            continue;

        auto ecclassId = classNameExp->GetInfo().GetMap().GetClass().GetId();
        exactList.push_back(NativeSqlBuilder(ecclassId.ToHexStr()));
        }

    // create coma seperated hex string of poly ids
    for (auto classNameExp : exp.ClassNames())
        {
        if (!classNameExp->GetPolymorphicInfo().IsPolymorphic())
            continue;

        auto ecclassId = classNameExp->GetInfo().GetMap().GetClass().GetId();
        polyList.push_back(NativeSqlBuilder(ecclassId.ToHexStr()));
        }

    const bool hasPolyList = !polyList.empty();
    const bool hasExactList = !exactList.empty();
    // optimized for exact case
    if (!hasPolyList && hasExactList)
        {
        NativeSqlBuilder exactConstraint;
        exactConstraint.Append(exactList, ",");
        nativeBuilder.AppendFormatted("IN (%s)", exactConstraint.GetSql().c_str());
        }
    else
        {
        // general case for poly only or ploy and exact
        NativeSqlBuilder polyConstraint;
        NativeSqlBuilder exactConstraint;
        polyConstraint.Append("BaseClassId IN (").Append(polyList, ",").Append(")");
        exactConstraint.Append("ClassId IN (").Append(exactList, ",").Append(")");

        // generate sql
        nativeBuilder.Append("IN (SELECT [ClassId] FROM [ec_cache_ClassHierarchy] WHERE ");
        if (hasPolyList && !hasExactList)
            nativeBuilder.Append(polyConstraint);

        if (!hasPolyList && hasExactList)
            nativeBuilder.Append(exactConstraint);

        if (hasPolyList && hasExactList)
            {
            nativeBuilder.Append(polyConstraint);
            nativeBuilder.Append(" OR ");
            nativeBuilder.Append(exactConstraint);
            }

        nativeBuilder.AppendParenRight();
        }
    if (exp.HasParentheses())
        nativeBuilder.AppendParenRight();

    nativeSqlSnippets.push_back(nativeBuilder);
    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static`
ECSqlStatus ECSqlExpPreparer::PrepareWindowFunctionClauseExp(ECSqlPrepareContext& ctx, WindowFunctionClauseExp const& exp)
    {
    NativeSqlBuilder::List nativeSqlBuilderSnippets;
    ctx.GetSqlBuilder().Append("WINDOW ");
    ECSqlStatus status = PrepareWindowDefinitionListExp(nativeSqlBuilderSnippets, ctx, *exp.GetWindowDefinitionListExp());
    if (!status.IsSuccess())
        return status;

    bool isFirstSnippet = true;
    for (auto const& snippet : nativeSqlBuilderSnippets)
        {
        if (!isFirstSnippet)
            {
            ctx.GetSqlBuilder().AppendComma();
            ctx.GetSqlBuilder().AppendSpace();
            }
        
        ctx.GetSqlBuilder().Append(snippet);
        isFirstSnippet = false;
        }

    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static`
ECSqlStatus ECSqlExpPreparer::PrepareWindowDefinitionListExp(NativeSqlBuilder::List& nativeSqlBuilderSnippets, ECSqlPrepareContext& ctx, WindowDefinitionListExp const& exp)
    {
    ECSqlStatus status;
    for (size_t nPos = 0; nPos < exp.GetChildrenCount(); nPos++)
        {
        NativeSqlBuilder nativeSqlBuilder;
        status = PrepareWindowDefinitionExp(nativeSqlBuilder, ctx, exp.GetChildren()[nPos]->GetAs<WindowDefinitionExp>());
        if (!status.IsSuccess())
            return status;

        nativeSqlBuilderSnippets.push_back(nativeSqlBuilder);
        }

    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static`
ECSqlStatus ECSqlExpPreparer::PrepareWindowDefinitionExp(NativeSqlBuilder& nativeSqlBuilder, ECSqlPrepareContext& ctx, WindowDefinitionExp const& exp)
    {
    ECSqlStatus status = AppendUnquotedName(nativeSqlBuilder, ctx, exp.GetWindowName());
    if (!status.IsSuccess())
        return status;

    nativeSqlBuilder.Append(" AS ");
    status = PrepareWindowSpecification(nativeSqlBuilder, ctx, *exp.GetWindowSpecification());
    if (!status.IsSuccess())
        return status;

    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static`
ECSqlStatus ECSqlExpPreparer::PrepareWindowFunctionExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, WindowFunctionExp const& exp)
    {
    ECSqlStatus status;
    NativeSqlBuilder nativeSqlBuilder;
    NativeSqlBuilder::List nativeSqlFunctionSnippets;
    status = PrepareFunctionCallExp(nativeSqlFunctionSnippets, ctx, exp.GetWindowFunctionCallExp()->GetAs<FunctionCallExp>());
    if (!status.IsSuccess())
        return status;
    
    for (auto snippet : nativeSqlFunctionSnippets)
        nativeSqlBuilder.Append(snippet);

    if (FilterClauseExp const * e = exp.GetFilterClauseExp())
        {
        status = PrepareFilterClauseExp(nativeSqlBuilder, ctx, *e);
        if (!status.IsSuccess())
            return status;
        }

    nativeSqlBuilder.Append(" OVER");
    if (WindowSpecification const * e = exp.GetWindowSpecification())
        {
        status = PrepareWindowSpecification(nativeSqlBuilder, ctx, *e);
        if (!status.IsSuccess())
            return status;
        
        nativeSqlSnippets.push_back(nativeSqlBuilder);
        return ECSqlStatus::Success;
        }
    else if (exp.GetWindowName().size() != 0)
        {
        nativeSqlBuilder.AppendSpace();
        status = AppendUnquotedName(nativeSqlBuilder, ctx, exp.GetWindowName());
        if (!status.IsSuccess())
            return status;

        nativeSqlSnippets.push_back(nativeSqlBuilder);
        return ECSqlStatus::Success;
        }
    else
        {
        ctx.Issues().Report(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0661, "Unsupported window function expression.");
        return ECSqlStatus::InvalidECSql;    
        }
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static`
ECSqlStatus ECSqlExpPreparer::PrepareWindowPartitionColumnReference(NativeSqlBuilder& nativeSqlBuilder, ECSqlPrepareContext& ctx, WindowPartitionColumnReferenceExp const& exp)
    {
    NativeSqlBuilder::List nativeSqlSnippets;
    ECSqlStatus status;
    switch (exp.GetColumnRef()->GetType())
        {
        case Exp::Type::PropertyName:
            status = ECSqlPropertyNameExpPreparer::Prepare(nativeSqlSnippets, ctx, exp.GetColumnRef()->GetAs<PropertyNameExp>());
            if (!status.IsSuccess())
                return status;
            break;
        case Exp::Type::EnumValue:
            status =  PrepareEnumValueExp(nativeSqlSnippets, ctx, exp.GetColumnRef()->GetAs<EnumValueExp>());
            if (!status.IsSuccess())
                return status;
            break;
        case Exp::Type::ExtractProperty:
            status =  PrepareExtractPropertyExp(nativeSqlSnippets, ctx, exp.GetColumnRef()->GetAs<ExtractPropertyValueExp>());
            if (!status.IsSuccess())
                return status;
            break;
        case Exp::Type::ExtractInstance:
            status = PrepareExtractInstanceExp(nativeSqlSnippets, ctx, exp.GetColumnRef()->GetAs<ExtractInstanceValueExp>());
            if (!status.IsSuccess())
                return status;
            break;
        }

    for (auto sqlBuilder : nativeSqlSnippets)
        nativeSqlBuilder.Append(sqlBuilder);

    if (exp.GetCollateClauseFunction() == WindowPartitionColumnReferenceExp::CollateClauseFunction::NotSpecified)
        return ECSqlStatus::Success;

    status = PrepareWindowPartitionColumnCollateFunction(nativeSqlBuilder, ctx, exp.GetCollateClauseFunction());
    if (!status.IsSuccess())
        return status;

    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static`
ECSqlStatus ECSqlExpPreparer::PrepareWindowPartitionColumnCollateFunction(NativeSqlBuilder& nativeSqlBuilder, ECSqlPrepareContext& ctx, WindowPartitionColumnReferenceExp::CollateClauseFunction collateFunction)
    {
    nativeSqlBuilder.Append(" COLLATE");
    switch (collateFunction)
        {
        case WindowPartitionColumnReferenceExp::CollateClauseFunction::Binary:
            nativeSqlBuilder.Append(" BINARY");
            break;
        case WindowPartitionColumnReferenceExp::CollateClauseFunction::NoCase:
            nativeSqlBuilder.Append(" NOCASE");
            break;
        case WindowPartitionColumnReferenceExp::CollateClauseFunction::Rtrim:
            nativeSqlBuilder.Append(" RTRIM");
            break;
        default:
            ctx.Issues().Report(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0662, "Unsupported COLLATE function.");
            return ECSqlStatus::InvalidECSql;
        }

    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static`
ECSqlStatus ECSqlExpPreparer::PrepareWindowPartitionColumnReferenceList(NativeSqlBuilder& nativeSqlBuilder, ECSqlPrepareContext& ctx, WindowPartitionColumnReferenceListExp const& exp)
    {
    nativeSqlBuilder.Append("PARTITION BY");
    ECSqlStatus status;
    bool isFirstItem = true;
    for (size_t nPos = 0; nPos < exp.GetChildrenCount(); nPos++)
        {
        if (!isFirstItem)
            nativeSqlBuilder.AppendComma();

        nativeSqlBuilder.AppendSpace();
        status = PrepareWindowPartitionColumnReference(nativeSqlBuilder, ctx, exp.GetChildren()[nPos]->GetAs<WindowPartitionColumnReferenceExp>());
        if (!status.IsSuccess())
            return status;
        
        isFirstItem = false;
        }
    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static`
ECSqlStatus ECSqlExpPreparer::PrepareWindowSpecification(NativeSqlBuilder& nativeSqlBuilder, ECSqlPrepareContext& ctx, WindowSpecification const& exp)
    {
    nativeSqlBuilder.AppendParenLeft();
    ECSqlStatus status;
    bool isFirstWindowSpecificationClause = true;
    if (exp.GetWindowName().size() != 0)
        {
        status = AppendUnquotedName(nativeSqlBuilder, ctx, exp.GetWindowName());
        if (!status.IsSuccess())
            return status;

        isFirstWindowSpecificationClause = false;
        }
    if (WindowPartitionColumnReferenceListExp const * e = exp.GetPartitionBy())
        {
        if (!isFirstWindowSpecificationClause)
            nativeSqlBuilder.AppendSpace();

        status = PrepareWindowPartitionColumnReferenceList(nativeSqlBuilder, ctx, *e);
        if (!status.IsSuccess())
            return status; 

        isFirstWindowSpecificationClause = false;
        }

    if (OrderByExp const * e = exp.GetOrderBy())
        {
        if (!isFirstWindowSpecificationClause)
            nativeSqlBuilder.AppendSpace();

        status = ECSqlExpPreparer::PrepareOrderByExp(nativeSqlBuilder, ctx, *e);
        if (!status.IsSuccess())
            return status;

        isFirstWindowSpecificationClause = false;
        }
    
    if (WindowFrameClauseExp const * e = exp.GetWindowFrameClause())
        {
        if (!isFirstWindowSpecificationClause)
            nativeSqlBuilder.AppendSpace();

        status = ECSqlExpPreparer::PrepareWindowFrameClauseExp(nativeSqlBuilder, ctx, *e);
        if (!status.IsSuccess())
            return status;
        }
        
    nativeSqlBuilder.AppendParenRight();
    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static`
ECSqlStatus ECSqlExpPreparer::PrepareFilterClauseExp(NativeSqlBuilder& nativeSqlBuilder, ECSqlPrepareContext& ctx, FilterClauseExp const& exp)
    {
    nativeSqlBuilder.Append(" FILTER (");
    ECSqlStatus status = PrepareWhereExp(nativeSqlBuilder, ctx, *exp.GetWhereExp());
    if (!status.IsSuccess())
        return status;

    nativeSqlBuilder.Append(")");
    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static`
ECSqlStatus ECSqlExpPreparer::PrepareWindowFrameClauseExp(NativeSqlBuilder& nativeSqlBuilder, ECSqlPrepareContext& ctx, WindowFrameClauseExp const& exp)
    {
    ECSqlStatus status = PrepareWindowFrameUnits(nativeSqlBuilder, ctx, exp.GetWindowFrameUnit());
    if (!status.IsSuccess())
        return status;

    if (WindowFrameStartExp const * startExp = exp.GetWindowFrameStartExp())
        {
        status = PrepareWindowFrameStartExp(nativeSqlBuilder, ctx, *startExp);
        if (!status.IsSuccess())
            return status;
        }
    else if (WindowFrameBetweenExp const * betweenExp = exp.GetWindowFrameBetweenExp())
        {
        status = PrepareWindowFrameBetweenExp(nativeSqlBuilder, ctx, *betweenExp);
        if (!status.IsSuccess())
            return status;
        }
    else
        {
        ctx.Issues().Report(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0661, "Unsupported window frame clause expression.");
        return ECSqlStatus::InvalidECSql;
        }

    if (exp.GetWindowFrameExclusionType() == WindowFrameClauseExp::WindowFrameExclusionType::NotSpecified)
        return ECSqlStatus::Success;

    status = PrepareWindowFrameExclusion(nativeSqlBuilder, ctx, exp.GetWindowFrameExclusionType());
    if (!status.IsSuccess())
        return status;

    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static`
ECSqlStatus ECSqlExpPreparer::PrepareWindowFrameUnits(NativeSqlBuilder& nativeSqlBuilder, ECSqlPrepareContext& ctx, WindowFrameClauseExp::WindowFrameUnit unit)
    {
    switch (unit)
        {
        case WindowFrameClauseExp::WindowFrameUnit::Rows:
            nativeSqlBuilder.Append("ROWS ");
            return ECSqlStatus::Success;
        case WindowFrameClauseExp::WindowFrameUnit::Range:
            nativeSqlBuilder.Append("RANGE ");
            return ECSqlStatus::Success;
        case WindowFrameClauseExp::WindowFrameUnit::Groups:
            nativeSqlBuilder.Append("GROUPS ");
            return ECSqlStatus::Success;
        default:
            ctx.Issues().Report(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0663, "Unsupported window frame unit.");
            return ECSqlStatus::InvalidECSql;
        }
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static`
ECSqlStatus ECSqlExpPreparer::PrepareWindowFrameStartExp(NativeSqlBuilder& nativeSqlBuilder, ECSqlPrepareContext& ctx, WindowFrameStartExp const& exp)
    {
    switch (exp.GetWindowFrameStartType())
        {
        case WindowFrameStartExp::WindowFrameStartType::CurrentRow:
            {
            nativeSqlBuilder.Append("CURRENT ROW");
            return ECSqlStatus::Success;
            }
        case WindowFrameStartExp::WindowFrameStartType::UnboundedPreceding:
            {
            nativeSqlBuilder.Append("UNBOUNDED PRECEDING");
            return ECSqlStatus::Success;
            }
        case WindowFrameStartExp::WindowFrameStartType::ValuePreceding:
            {
            NativeSqlBuilder::List nativeSqlSnippets;
            ECSqlStatus status = PrepareValueExp(nativeSqlSnippets, ctx, *exp.GetValueExp());
            if (!status.IsSuccess())
                return status;
            
            for (const auto& snippet: nativeSqlSnippets)
                nativeSqlBuilder.Append(snippet);
            
            nativeSqlBuilder.Append(" PRECEDING");
            return ECSqlStatus::Success;
            }
        default:
            {
            ctx.Issues().Report(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0664, "Unsupported window frame start expression.");
            return ECSqlStatus::InvalidECSql;
            }
        }
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static`
ECSqlStatus ECSqlExpPreparer::PrepareWindowFrameBetweenExp(NativeSqlBuilder& nativeSqlBuilder, ECSqlPrepareContext& ctx, WindowFrameBetweenExp const& exp)
    {
    ECSqlStatus status;
    nativeSqlBuilder.Append("BETWEEN ");
    status = PrepareFirstWindowFrameBound(nativeSqlBuilder, ctx, *exp.GetFirstWindowFrameBoundExp());
    if (!status.IsSuccess())
        return status;

    nativeSqlBuilder.Append(" AND ");
    status = PrepareSecondWindowFrameBound(nativeSqlBuilder, ctx, *exp.GetSecondWindowFrameBoundExp());
    if (!status.IsSuccess())
        return status;

    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static`
ECSqlStatus ECSqlExpPreparer::PrepareFirstWindowFrameBound(NativeSqlBuilder& nativeSqlBuilder, ECSqlPrepareContext& ctx, FirstWindowFrameBoundExp const& exp)
    {
    const auto windowFrameBoundType = exp.GetWindowFrameBoundType();
    switch (windowFrameBoundType)
        {
        case FirstWindowFrameBoundExp::WindowFrameBoundType::UnboundedPreceding:
            {
            nativeSqlBuilder.Append("UNBOUNDED PRECEDING");
            return ECSqlStatus::Success;
            }
        case FirstWindowFrameBoundExp::WindowFrameBoundType::CurrentRow:
            {
            nativeSqlBuilder.Append("CURRENT ROW");
            return ECSqlStatus::Success;
            }
        case FirstWindowFrameBoundExp::WindowFrameBoundType::ValueFollowing:
        case FirstWindowFrameBoundExp::WindowFrameBoundType::ValuePreceding:
            {
            NativeSqlBuilder::List nativeSqlSnippets;
            ECSqlStatus status = PrepareValueExp(nativeSqlSnippets, ctx, *exp.GetValueExp());
            if (!status.IsSuccess())
                return status;

            for (const auto& snippet : nativeSqlSnippets)
                nativeSqlBuilder.Append(snippet);

            nativeSqlBuilder.Append(windowFrameBoundType == FirstWindowFrameBoundExp::WindowFrameBoundType::ValuePreceding ? " PRECEDING" : " FOLLOWING");
            return ECSqlStatus::Success;
            }
        default:
            {
            ctx.Issues().Report(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0665, "Unsupported first window frame bound expression.");
            return ECSqlStatus::InvalidECSql;
            }
        }
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static`
ECSqlStatus ECSqlExpPreparer::PrepareSecondWindowFrameBound(NativeSqlBuilder& nativeSqlBuilder, ECSqlPrepareContext& ctx, SecondWindowFrameBoundExp const& exp)
    {
    const auto windowFrameBoundType = exp.GetWindowFrameBoundType();
    switch (windowFrameBoundType)
        {
        case SecondWindowFrameBoundExp::WindowFrameBoundType::UnboundedFollowing:
            {
            nativeSqlBuilder.Append("UNBOUNDED FOLLOWING");
            return ECSqlStatus::Success;
            }
        case SecondWindowFrameBoundExp::WindowFrameBoundType::CurrentRow:
            {
            nativeSqlBuilder.Append("CURRENT ROW");
            return ECSqlStatus::Success;
            }
        case SecondWindowFrameBoundExp::WindowFrameBoundType::ValueFollowing:
        case SecondWindowFrameBoundExp::WindowFrameBoundType::ValuePreceding:
            {
            NativeSqlBuilder::List nativeSqlSnippets;
            ECSqlStatus status = PrepareValueExp(nativeSqlSnippets, ctx, *exp.GetValueExp());
            if (!status.IsSuccess())
                return status;

            for (const auto& snippet : nativeSqlSnippets)
                nativeSqlBuilder.Append(snippet);

            nativeSqlBuilder.Append(windowFrameBoundType == SecondWindowFrameBoundExp::WindowFrameBoundType::ValuePreceding ? " PRECEDING " : " FOLLOWING");
            return ECSqlStatus::Success;
            }
        default:
            {
            ctx.Issues().Report(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0666, "Unsupported first window frame bound expression.");
            return ECSqlStatus::InvalidECSql;
            }
        }
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static`
ECSqlStatus ECSqlExpPreparer::PrepareWindowFrameExclusion(NativeSqlBuilder& nativeSqlBuilder, ECSqlPrepareContext& ctx, WindowFrameClauseExp::WindowFrameExclusionType exclusionType)
    {
    switch (exclusionType)
        {
        case WindowFrameClauseExp::WindowFrameExclusionType::ExcludeCurrentRow:
            nativeSqlBuilder.Append(" EXCLUDE CURRENT ROW");
            return ECSqlStatus::Success;
        case WindowFrameClauseExp::WindowFrameExclusionType::ExcludeGroup:
            nativeSqlBuilder.Append(" EXCLUDE GROUP");
            return ECSqlStatus::Success;  
        case WindowFrameClauseExp::WindowFrameExclusionType::ExcludeNoOthers:
            nativeSqlBuilder.Append(" EXCLUDE NO OTHERS");
            return ECSqlStatus::Success;  
        case WindowFrameClauseExp::WindowFrameExclusionType::ExcludeTies:
            nativeSqlBuilder.Append(" EXCLUDE CURRENT ROW");
            return ECSqlStatus::Success;
        default:
            ctx.Issues().Report(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0667, "Unsupported first window frame exclusion expression.");
            return ECSqlStatus::InvalidECSql;
        }
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
bool ECSqlExpPreparer::QueryOptionExperimentalFeaturesEnabled(ECDbCR db, ExpCR exp)
    {
    return OptionsExp::FindLocalOrInheritedOption<bool>(
        exp,
        OptionsExp::ENABLE_EXPERIMENTAL_FEATURES,
        [](OptionExp const& opt) { return opt.asBool(); },
        [&db]() { return db.GetECSqlConfig().GetExperimentalFeaturesEnabled(); });
    }
//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
bool ECSqlExpPreparer::QueryOptionNavRelClassIdFallback(ExpCR exp)
    {
    return OptionsExp::FindLocalOrInheritedOption<bool>(
        exp,
        OptionsExp::NAV_REL_CLASSID_FALLBACK,
        [](OptionExp const& opt) { return opt.asBool(); },
        []() { return false; });
    }
//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
unsigned int ECSqlExpPreparer::QueryOptionsInstanceFlags(ExpCR exp)
    {
    const auto useJsPropName = OptionsExp::FindLocalOrInheritedOption<bool>(exp, OptionsExp::USE_JS_PROP_NAMES, [](OptionExp const& opt) { return opt.asBool(); }, []() { return false; });
    const auto doNotTruncateBlob = OptionsExp::FindLocalOrInheritedOption<bool>(exp, OptionsExp::DO_NOT_TRUNCATE_BLOB, [](OptionExp const& opt) { return opt.asBool(); }, []() { return false; });
    unsigned int flags = 0;
    if (useJsPropName) flags |= InstanceReader::FLAGS_UseJsPropertyNames;
    if (doNotTruncateBlob) flags |= InstanceReader::FLAGS_DoNotTruncateBlobs;
    return flags;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareExtractPropertyExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, ExtractPropertyValueExp const& exp) {
    NativeSqlBuilder builder;
    NativeSqlBuilder::List classIdSql;
    NativeSqlBuilder::List instanceIdSql;

    auto rc = PrepareValueExp(classIdSql, ctx, exp.GetClassIdPropExp());
    if (rc != ECSqlStatus::Success) {
        return rc;
    }

    rc = PrepareValueExp(instanceIdSql, ctx, exp.GetInstanceIdPropExp());
    if (rc != ECSqlStatus::Success) {
        return rc;
    }

    const auto flags = QueryOptionsInstanceFlags(exp);
    builder.AppendFormatted("extract_prop(%s,%s,'%s',0x%x%s)",
        classIdSql.front().GetSql().c_str(),
        instanceIdSql.front().GetSql().c_str(),
        LiteralValueExp::EscapeStringLiteral(exp.GetTargetPath().ToString()).c_str(),
        flags,
        exp.GetSqlAnchor([&](Utf8CP name) {
            return ctx.GetAnchors().CreateAnchor(name);
        }).c_str());

    nativeSqlSnippets.push_back(std::move(builder));
    return ECSqlStatus::Success;
}

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+--------
//static
ECSqlStatus ECSqlExpPreparer::PrepareExtractInstanceExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, ExtractInstanceValueExp const& exp) {
    NativeSqlBuilder builder;
    NativeSqlBuilder::List classIdSql;
    NativeSqlBuilder::List instanceIdSql;
    auto rc = PrepareValueExp(classIdSql, ctx, exp.GetClassIdPropExp());
    if (rc != ECSqlStatus::Success) {
        return rc;
    }

    rc = PrepareValueExp(instanceIdSql, ctx, exp.GetInstanceIdPropExp());
    if (rc != ECSqlStatus::Success) {
        return rc;
    }

    const auto flags = QueryOptionsInstanceFlags(exp);
    builder.AppendFormatted("json(extract_inst(%s,%s, 0x%x))", classIdSql.front().GetSql().c_str(),instanceIdSql.front().GetSql().c_str(), flags);
    nativeSqlSnippets.push_back(std::move(builder));
    ctx.SetIsInstanceQuery(true);
    return ECSqlStatus::Success;
}
//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+--------
//static
ECSqlStatus ECSqlExpPreparer::PrepareValueExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, ValueExp const& exp)
    {
    switch (exp.GetType())
        {
            case Exp::Type::ExtractProperty:
                return PrepareExtractPropertyExp(nativeSqlSnippets, ctx, exp.GetAs<ExtractPropertyValueExp>());
            case Exp::Type::ExtractInstance:
                return PrepareExtractInstanceExp(nativeSqlSnippets, ctx, exp.GetAs<ExtractInstanceValueExp>());
            case Exp::Type::BetweenRangeValue:
                return PrepareBetweenRangeValueExp(nativeSqlSnippets, ctx, exp.GetAs<BetweenRangeValueExp>());
            case Exp::Type::BinaryValue:
                return PrepareBinaryValueExp(nativeSqlSnippets, ctx, exp.GetAs<BinaryValueExp>());
            case Exp::Type::Cast:
                return PrepareCastExp(nativeSqlSnippets, ctx, exp.GetAs<CastExp>());
            case Exp::Type::LiteralValue:
                return PrepareLiteralValueExp(nativeSqlSnippets, ctx, exp.GetAs<LiteralValueExp>());
            case Exp::Type::FunctionCall:
                return PrepareFunctionCallExp(nativeSqlSnippets, ctx, exp.GetAs<FunctionCallExp>());
            case Exp::Type::LikeRhsValue:
                return PrepareLikeRhsValueExp(nativeSqlSnippets, ctx, exp.GetAs<LikeRhsValueExp>());
            case Exp::Type::Parameter:
                return PrepareParameterExp(nativeSqlSnippets, ctx, exp.GetAs<ParameterExp>());
            case Exp::Type::PropertyName:
                return ECSqlPropertyNameExpPreparer::Prepare(nativeSqlSnippets, ctx, exp.GetAs<PropertyNameExp>());
            case Exp::Type::SubqueryValue:
                return PrepareSubqueryValueExp(nativeSqlSnippets, ctx, exp.GetAs<SubqueryValueExp>());
            case Exp::Type::UnaryValue:
                return PrepareUnaryValueExp(nativeSqlSnippets, ctx, exp.GetAs<UnaryValueExp>());
            case Exp::Type::EnumValue:
                return PrepareEnumValueExp(nativeSqlSnippets, ctx, exp.GetAs<EnumValueExp>());
            case Exp::Type::SearchCaseValue:
                return PrepareCaseExp(nativeSqlSnippets, ctx, exp.GetAs<SearchCaseValueExp>());
            case Exp::Type::IIF:
                return PrepareIIFExp(nativeSqlSnippets, ctx, exp.GetAs<IIFExp>());
            case Exp::Type::TypeList:
                return PrepareTypeListExp(nativeSqlSnippets, ctx, exp.GetAs<TypeListExp>());
            case Exp::Type::CommonTablePropertyName:{
                auto& ctp = exp.GetAs<CommonTablePropertyNameExp>();
                auto  ctpName = ctp.GetBlockNameExp();
                const int columnCount = exp.GetTypeInfo().IsPoint() ? (exp.GetTypeInfo().GetPrimitiveType() == PRIMITIVETYPE_Point2d ? 2 : 3) : 1;
                for (int i = 0; i < columnCount; ++i) {
                    NativeSqlBuilder builder;
                    if (ctpName != nullptr) {
                        ECSqlStatus nameStatus = AppendUnquotedName(builder, ctx, ctpName->GetAlias().empty() ? ctpName->GetName() : ctpName->GetAlias());
                        if (!nameStatus.IsSuccess())
                            return nameStatus;
                        builder.AppendDot();
                    }
                    if (columnCount == 1) {
                        ECSqlStatus nameStatus = AppendUnquotedName(builder, ctx, ctp.GetName());
                        if (!nameStatus.IsSuccess())
                            return nameStatus;
                    } else
                        {
                        auto const* block = ctp.GetTarget().FindParent(Exp::Type::CommonTableBlock);
                        if (block == nullptr)
                            {
                            BeAssert(false && "A CTE property must belong to a common table block.");
                            return ECSqlStatus::Error;
                            }
                        builder.AppendEscaped(block->GetAs<CommonTableBlockExp>().GetPointColumnName(ctp.GetName(), i));
                        }
                    if (exp.GetParent() != nullptr && exp.GetParent()->GetType() == Exp::Type::DerivedProperty) {
                        auto& nestedAlias = exp.GetParent()->GetAs<DerivedPropertyExp>().GetNestedAlias();
                        if (!nestedAlias.empty())
                            {
                            builder.AppendSpace();
                            if (columnCount == 1) {
                                ECSqlStatus nameStatus = AppendUnquotedName(builder, ctx, nestedAlias);
                                if (!nameStatus.IsSuccess())
                                    return nameStatus;
                            } else
                                builder.AppendEscaped(Utf8PrintfString("%s_%d", nestedAlias.c_str(), i));
                            }
                    }
                    nativeSqlSnippets.push_back(builder);
                }
                return ECSqlStatus::Success;
            }
            case Exp::Type::WindowFunction:
                return PrepareWindowFunctionExp(nativeSqlSnippets, ctx, exp.GetAs<WindowFunctionExp>());
            case Exp::Type::NavValueCreationFunc:
                return PrepareNavValueCreationFuncExp(nativeSqlSnippets, ctx, exp.GetAs<NavValueCreationFuncExp>());
            default:
                break;
            }

    BeAssert(false && "ECSqlPreparer::PrepareValueExp> Unhandled ValueExp subclass.");
    return ECSqlStatus::Error;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+--------
//static
ECSqlStatus ECSqlExpPreparer::PrepareValueExpListExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, ValueExpListExp const& exp, bool encloseInParentheses)
    {
    BeAssert(nativeSqlSnippets.empty());
    bool isFirstExp = true;
    for (Exp const* valueExp : exp.GetChildren())
        {
        NativeSqlBuilder::List listItemExpBuilders;
        auto stat = PrepareValueExp(listItemExpBuilders, ctx, valueExp->GetAs<ValueExp>());
        if (!stat.IsSuccess())
            return stat;

        for (size_t i = 0; i < listItemExpBuilders.size(); i++)
            {
            if (isFirstExp)
                {
                NativeSqlBuilder builder;
                if (encloseInParentheses)
                    builder.AppendParenLeft();

                builder.Append(listItemExpBuilders[i]);
                nativeSqlSnippets.push_back(builder);
                }
            else
                {
                auto& builder = nativeSqlSnippets[i];
                builder.AppendComma().Append(listItemExpBuilders[i]);
                }
            }

        isFirstExp = false;
        }

    //finally add closing parenthesis to all list snippets we created
    if (encloseInParentheses)
        for_each(nativeSqlSnippets.begin(), nativeSqlSnippets.end(), [] (NativeSqlBuilder& builder) { builder.AppendParenRight(); });

    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareValueExpListExp(NativeSqlBuilder::ListOfLists& nativeSqlSnippetLists, ECSqlPrepareContext& ctx, ValueExpListExp const& exp, NativeSqlBuilder::ListOfLists& targetNativeSqlSnippetLists)
    {
    BeAssert(nativeSqlSnippetLists.empty());
    size_t index = 0;
    for (Exp const* childExp : exp.GetChildren())
        {
        BeAssert(childExp != nullptr);
        ValueExp const& valueExp = childExp->GetAs<ValueExp>();
        const size_t targetNativeSqlSnippetCount = targetNativeSqlSnippetLists[index].size();

        NativeSqlBuilder::List nativeSqlSnippets;

        //If target expression does not have any SQL snippets, it means the expression is not necessary in SQLite SQL (e.g. for source/target class id props)
        //In that case the respective value exp does not need to be prepared either.
        ECSqlStatus stat = ECSqlStatus::Success;
        if (valueExp.IsParameterExp())
            stat = PrepareParameterExp(nativeSqlSnippets, ctx, valueExp.GetAs<ParameterExp>());
        else if (valueExp.GetTypeInfo().IsNull())
            {
            if (targetNativeSqlSnippetCount > 0)
                {
                //if value is null exp, we need to pass target operand snippets
                stat = PrepareNullExp(nativeSqlSnippets, ctx, valueExp, targetNativeSqlSnippetCount);
                }
            }
        else if (targetNativeSqlSnippetCount > 0)
            stat = PrepareValueExp(nativeSqlSnippets, ctx, valueExp);

        if (!stat.IsSuccess())
            return stat;

        nativeSqlSnippetLists.push_back(std::move(nativeSqlSnippets));
        index++;
        }

    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareWhereExp(NativeSqlBuilder& nativeSqlSnippet, ECSqlPrepareContext& ctx, WhereExp const& exp)
    {
    nativeSqlSnippet.Append("WHERE ");
    return PrepareSearchConditionExp(nativeSqlSnippet, ctx, *exp.GetSearchConditionExp());
    }


//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::GenerateECClassIdFilter(Utf8StringR filterSqlExpression, ClassNameExp const& exp)
    {
    ClassMap const& classMap = exp.GetInfo().GetMap();
    DbTable const& contextTable = classMap.GetPrimaryTable();
    DbColumn const& classIdColumn = contextTable.GetECClassIdColumn();

    //if no class id column exists -> no system where clause
    if (classIdColumn.GetPersistenceType() == PersistenceType::Virtual)
        return ECSqlStatus::Success;

    StorageDescription const& desc = classMap.GetStorageDescription();
    Partition const* partition = desc.GetHorizontalPartition(contextTable);
    if (partition == nullptr)
        {
        if (!desc.GetVerticalPartitions().empty())
            partition = desc.GetVerticalPartition(contextTable);

        if (partition == nullptr)
            {
            BeAssert(false && "Should always find a partition for the given table");
            return ECSqlStatus::Error;
            }
        }

    Utf8Char classIdStr[ECClassId::ID_STRINGBUFFER_LENGTH];
    classMap.GetClass().GetId().ToString(classIdStr);

    Utf8String classIdColSql(classIdColumn.GetName());

    if (exp.GetPolymorphicInfo().IsOnly())
        {
        if (partition->IsSharedTable())
            filterSqlExpression.append(classIdColSql).append("=").append(classIdStr);

        return ECSqlStatus::Success;
        }

    if (partition->NeedsECClassIdFilter())
        filterSqlExpression.append(classIdColSql).append(" IN (SELECT ClassId FROM [").append(classMap.GetSchemaManager().GetTableSpace().GetName()).append("]." TABLE_ClassHierarchyCache " WHERE BaseClassId=").append(classIdStr).append(")");

    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
ECSqlStatus ECSqlExpPreparer::PrepareNavValueCreationFuncExp(NativeSqlBuilder::List& nativeSqlSnippets, ECSqlPrepareContext& ctx, NavValueCreationFuncExp const& exp)
    {
    auto property = ctx.GetECDb().Schemas()
        .GetClass(
            exp.GetClassNameExp()->GetSchemaName(),
            exp.GetClassNameExp()->GetClassName()
        )->GetPropertyP(exp.GetPropertyNameExp()->GetResolvedPropertyPath()[0].GetName());

    if (!property->GetIsNavigation())
        {
        ctx.Issues().Report(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0720, "NAV function expects first argument to be an ECNavigation property.");
        return ECSqlStatus::InvalidECSql;
        }

    if ((exp.GetIdArgExp()->GetType() == Exp::Type::LiteralValue && !exp.GetIdArgExp()->GetTypeInfo().IsExactNumeric()) || (exp.GetRelECClassIdExp() != nullptr && exp.GetRelECClassIdExp()->GetType() == Exp::Type::LiteralValue && !exp.GetRelECClassIdExp()->GetTypeInfo().IsExactNumeric()))
        {
        ctx.Issues().Report(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0721, "NAV function expects second and third arguments to be positive integers.");
        return ECSqlStatus::InvalidECSql;
        }

    auto isUnaryValueValidForId = [&ctx](UnaryValueExp const * argExp) {
        if (argExp->GetOperator() == UnaryValueExp::Operator::Minus || (argExp->GetOperand()->GetType() == Exp::Type::LiteralValue && argExp->GetOperand()->GetAs<LiteralValueExp>().GetRawValue() == "0"))
            {
            ctx.Issues().Report(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0721, "NAV function expects second and third arguments to be positive integers.");
            return false;
            }
        return true;
    };

    auto isLiteralValueValidForId = [&ctx](LiteralValueExp const * argExp) {
        if (argExp->GetRawValue() == "0")
            {
            ctx.Issues().Report(IssueSeverity::Error, IssueCategory::BusinessProperties, IssueType::ECSQL, ECDbIssueId::ECDb_0721, "NAV function expects second and third arguments to be positive integers.");
            return false;
            }
        return true;
    };

    if (exp.GetIdArgExp()->GetType() == Exp::Type::UnaryValue && !isUnaryValueValidForId(exp.GetIdArgExp()->GetAsCP<UnaryValueExp>()))
        return ECSqlStatus::InvalidECSql;

    if (exp.GetIdArgExp()->GetType() == Exp::Type::LiteralValue && !isLiteralValueValidForId(exp.GetIdArgExp()->GetAsCP<LiteralValueExp>()))
        return ECSqlStatus::InvalidECSql;

    if (exp.GetRelECClassIdExp() != nullptr && exp.GetRelECClassIdExp()->GetType() == Exp::Type::UnaryValue && !isUnaryValueValidForId(exp.GetRelECClassIdExp()->GetAsCP<UnaryValueExp>()))
        return ECSqlStatus::InvalidECSql;

    if (exp.GetRelECClassIdExp() != nullptr && exp.GetRelECClassIdExp()->GetType() == Exp::Type::LiteralValue && !isLiteralValueValidForId(exp.GetRelECClassIdExp()->GetAsCP<LiteralValueExp>()))
        return ECSqlStatus::InvalidECSql;


    NativeSqlBuilder idBuilder;
    NativeSqlBuilder relECClassIdBuilder;
    NativeSqlBuilder::List idNativeSql;
    NativeSqlBuilder::List relECClassIdNativeSql;
    if (ctx.GetCurrentScope().IsRootScope() && ctx.GetCreateField())
        ECSqlFieldFactory::CreateField(ctx, exp.GetColumnRefExp(), ctx.GetCurrentScope().GetNativeSqlSelectClauseColumnCount());

    auto stat = PrepareValueExp(idNativeSql, ctx, *exp.GetIdArgExp());
    if (!stat.IsSuccess())
        return stat;

    if (exp.GetRelECClassIdExp() == nullptr)
        relECClassIdNativeSql.push_back(NativeSqlBuilder (std::to_string(property->GetAsNavigationProperty()->GetRelationshipClass()->GetId().GetValue())));
    else
        stat = PrepareValueExp(relECClassIdNativeSql, ctx, *exp.GetRelECClassIdExp());
    
    if (!stat.IsSuccess())
        return stat;

    Utf8CP navName = exp.GetParent()->GetAs<DerivedPropertyExp>().GetNestedAlias().empty() ? exp.GetColumnRefExp()->GetColumnAlias().c_str() : exp.GetParent()->GetAs<DerivedPropertyExp>().GetNestedAlias().c_str();
    idBuilder.Append(idNativeSql.at(0).GetSql()).AppendSpace().Append("[").Append(navName).Append("_0]");
    nativeSqlSnippets.push_back(idBuilder);
    relECClassIdBuilder.Append(relECClassIdNativeSql.at(0).GetSql()).AppendSpace().Append("[").Append(navName).Append("_1]");
    if (exp.GetIdArgExp()->GetType() == Exp::Type::PropertyName)
        {
        if (exp.GetParent()->GetParent()->GetParent()->GetAs<SingleSelectStatementExp>().GetFrom() == nullptr)
            {
            BeAssert(false && "If class name specified, FROM clause should be specified as well");
            return ECSqlStatus::Error;
            }
        nativeSqlSnippets.push_back(relECClassIdBuilder);
        return ECSqlStatus::Success;
        }

    nativeSqlSnippets.push_back(relECClassIdBuilder);
    return ECSqlStatus::Success;
    }

//-----------------------------------------------------------------------------------------
// @bsimethod
//+---------------+---------------+---------------+---------------+---------------+------
//static
BooleanSqlOperator ECSqlExpPreparer::DetermineCompoundLogicalOpForCompoundExpressions(BooleanSqlOperator op)
    {
    //for positive operators the elements of the compound exp are ANDed together. For negative ones they are ORed together
    //Ex: ECSQL: MyPoint = MyOtherPoint -> SQL: MyPoint_x = MyOtherPoint_x AND MyPoint_y = MyOtherPoint_y
    //    ECSQL: MyPoint <> MyOtherPoint -> SQL: MyPoint_x <> MyOtherPoint_x OR MyPoint_y <> MyOtherPoint_y

    switch (op)
        {
            case BooleanSqlOperator::IsNot:
            case BooleanSqlOperator::NotBetween:
            case BooleanSqlOperator::NotEqualTo:
            case BooleanSqlOperator::NotIn:
            case BooleanSqlOperator::NotLike:
            case BooleanSqlOperator::NotMatch:
                return BooleanSqlOperator::Or;

            default:
                return BooleanSqlOperator::And;
            }
    }

END_BENTLEY_SQLITE_EC_NAMESPACE
