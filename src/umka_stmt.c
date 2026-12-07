#define __USE_MINGW_ANSI_STDIO 1

#include <stdio.h>
#include <string.h>

#include "umka_stmt.h"
#include "umka_expr.h"
#include "umka_decl.h"


static void parseStmtList(Umka *umka, bool *isTerminating);
static void parseBlock(Umka *umka, bool *isTerminating);


void doZeroVar(Umka *umka, const Ident *ident)
{
    if (ident->block == 0)
        constZero(ident->ptr, typeSize(&umka->types, ident->type));
    else
    {
        doPushVarPtr(umka, ident);
        genZero(&umka->gen, typeSize(&umka->types, ident->type));
    }
}


void doResolveExtern(Umka *umka)
{
    for (const Ident *ident = umka->idents.first; ident; ident = ident->next)
    {
        if (ident->module == umka->blocks.module)
        {
            if (ident->prototypeOffset >= 0)
            {
                External *external = externalFind(&umka->externals, ident->name);

                // Try to find the function in the external function list or in an external implementation library
                void *fn = NULL;
                if (external)
                {
                    if (external->resolved)
                        umka->error.handler(umka->error.context, "External %s is already resolved", ident->name);

                    if (!umka->lex.hasSourceString || (external->resolveInTrusted && !umka->lex.trusted))
                        umka->error.handler(umka->error.context, "Cannot resolve %s in this module", ident->name);

                    fn = external->entry;
                    external->resolved = true;
                }
                else
                    fn = moduleGetImplLibFunc(umka->modules.module[umka->blocks.module], ident->name);

                if (!fn)
                    umka->error.handler(umka->error.context, "Unresolved prototype of %s", ident->name);

                blocksEnterFn(&umka->blocks, ident);
                genEntryPoint(&umka->gen, ident->prototypeOffset);
                genEnterFrameStub(&umka->gen);

                // All parameters must be declared, since #upvalues may need to be assigned
                for (int i = 0; i < ident->type->sig->numParams; i++)
                    identAllocParam(&umka->idents, &umka->types, &umka->modules, &umka->blocks, ident->type->sig, i);

                // Assign upvalue provided from C
                if (external && external->upvalue)
                {
                    const Ident *upvaluesParamIdent = identAssertFind(&umka->idents, &umka->modules, &umka->blocks, umka->blocks.module, "#upvalues", NULL);
                    
                    Interface *upvalue = storageAdd(&umka->storage, sizeof(Interface));
                    upvalue->self = external->upvalue;
                    upvalue->selfType = umka->types.predecl.ptrVoidType;
                    
                    doPushVarPtr(umka, upvaluesParamIdent);
                    genPushGlobalPtr(&umka->gen, upvalue);
                    genDeref(&umka->gen, TYPE_INTERFACE);
                    genAssign(&umka->gen, upvaluesParamIdent->type);
                }
                
                genCallExtern(&umka->gen, fn);

                const StackFrameLayout *layout = typeMakeStackFrameLayout(&umka->types, ident->type->sig, 0);
                
                genLeaveFrameFixup(&umka->gen, layout);
                genReturn(&umka->gen, layout->numParamSlots);

                identFree(&umka->idents, blocksCurrent(&umka->blocks));
                blocksLeave(&umka->blocks);
            }

            identWarnIfUnused(&umka->idents, ident);
        }
    }
}


static bool doShortVarDeclLookahead(Umka *umka)
{
    // ident {"," ident} ":="
    Lexer lookaheadLex = umka->lex;
    while (1)
    {
        if (lookaheadLex.tok.kind != TOK_IDENT)
            return false;

        lexNext(&lookaheadLex);
        if (lookaheadLex.tok.kind != TOK_COMMA)
            break;

        lexNext(&lookaheadLex);
    }
    return lookaheadLex.tok.kind == TOK_COLONEQ;
}


static bool doTypeSwitchStmtLookahead(Umka *umka)
{
    // "switch" ident ":=" "type"
    Lexer lookaheadLex = umka->lex;
    if (lookaheadLex.tok.kind != TOK_SWITCH)
        return false;

    lexNext(&lookaheadLex);
    if (lookaheadLex.tok.kind != TOK_IDENT)
        return false;

    lexNext(&lookaheadLex);
    if (lookaheadLex.tok.kind != TOK_COLONEQ)
        return false;

    lexNext(&lookaheadLex);
    if (lookaheadLex.tok.kind != TOK_TYPE)
        return false;

    return true;
}


static bool doForPostIncDecStmtLookahead(Umka *umka)
{
    // ident ("++" | "--")
    Lexer lookaheadLex = umka->lex;
    if (lookaheadLex.tok.kind != TOK_IDENT)
        return false;

    lexNext(&lookaheadLex);
    if (lookaheadLex.tok.kind != TOK_PLUSPLUS && lookaheadLex.tok.kind != TOK_MINUSMINUS)
        return false;

    return true;
}


static bool doFnDeclLookahead(Umka *umka)
{
    // "fn" ident
    Lexer lookaheadLex = umka->lex;
    if (lookaheadLex.tok.kind != TOK_FN)
        return false;

    lexNext(&lookaheadLex);
    return lookaheadLex.tok.kind == TOK_IDENT;
}


static bool doEmptyStmtLookahead(Umka *umka)
{
    const TokenKind kind = umka->lex.tok.kind;
    return kind == TOK_SEMICOLON || kind == TOK_IMPLICIT_SEMICOLON || kind == TOK_RBRACE || kind == TOK_CASE || kind == TOK_DEFAULT;
}


// singleAssignmentStmt = designator "=" expr.
static void parseSingleAssignmentStmt(Umka *umka, const Type *type, Const *varPtrConst)
{
    if (!typeStructured(type))
    {
        if (type->kind != TYPE_PTR || type->base->kind == TYPE_VOID)
            umka->error.handler(umka->error.context, "Left side cannot be assigned to");
        type = type->base;
    }

    const Type *rightType = type;
    Const rightConstantBuf, *rightConstant = varPtrConst ? &rightConstantBuf : NULL;

    parseExpr(umka, &rightType, rightConstant);

    if (typeExprListStruct(rightType))
        umka->error.handler(umka->error.context, "1 expression expected but %d found", rightType->numItems);

    doAssertImplicitTypeConv(umka, type, &rightType, rightConstant);

    if (varPtrConst)                                // Initialize global variable
        constAssign(&umka->consts, varPtrConst->ptrVal, rightConstant, type->kind, typeSize(&umka->types, type));
    else                                            // Assign to variable
        genAssign(&umka->gen, type);
}


// listAssignmentStmt = designatorList "=" exprList.
static void parseListAssignmentStmt(Umka *umka, const Type *type, Const *varPtrConstList)
{
    Type *derefLeftListType = typeAdd(&umka->types, &umka->blocks, TYPE_STRUCT);
    derefLeftListType->isExprList = true;

    for (int i = 0; i < type->numItems; i++)
    {
        const Type *leftType = type->field[i]->type;
        if (!typeStructured(leftType))
        {
            if (leftType->kind != TYPE_PTR || leftType->base->kind == TYPE_VOID)
                umka->error.handler(umka->error.context, "Left side cannot be assigned to");
            leftType = leftType->base;
        }
        typeAddField(&umka->types, derefLeftListType, leftType, NULL);
    }

    const Type *rightListType = derefLeftListType;
    Const rightListConstantBuf, *rightListConstant = varPtrConstList ? &rightListConstantBuf : NULL;
    parseExprList(umka, &rightListType, rightListConstant);

    const int numExpr = typeExprListStruct(rightListType) ? rightListType->numItems : 1;
    if (numExpr != type->numItems)
        umka->error.handler(umka->error.context, "%d expressions expected but %d found", type->numItems, numExpr);

    for (int i = type->numItems - 1; i >= 0; i--)
    {
        const Type *leftType = derefLeftListType->field[i]->type;
        const Type *rightType = rightListType->field[i]->type;

        if (varPtrConstList)                                // Initialize global variables
        {
            Const rightConstantBuf = {.ptrVal = (char *)rightListConstant->ptrVal + rightListType->field[i]->offset};
            constDeref(&umka->consts, &rightConstantBuf, rightType->kind);

            doAssertImplicitTypeConv(umka, leftType, &rightType, &rightConstantBuf);

            constAssign(&umka->consts, varPtrConstList[i].ptrVal, &rightConstantBuf, leftType->kind, typeSize(&umka->types, leftType));
        }
        else                                                // Assign to variable
        {
            genDup(&umka->gen);                                             // Duplicate expression list pointer
            genPopReg(&umka->gen, REG_EXPR_LIST);                           // Save expression list pointer
            genGetFieldPtr(&umka->gen, rightListType->field[i]->offset);    // Get expression pointer
            genDeref(&umka->gen, rightType->kind);                          // Get expression value

            doAssertImplicitTypeConv(umka, leftType, &rightType, NULL);

            genAssign(&umka->gen, leftType);   // Assign expression to variable
            genPushReg(&umka->gen, REG_EXPR_LIST);                          // Restore expression list pointer
        }
    }

    if (!varPtrConstList)
        genPop(&umka->gen);                                                 // Remove expression list pointer
}


// assignmentStmt = singleAssignmentStmt | listAssignmentStmt.
void parseAssignmentStmt(Umka *umka, const Type *type, Const *varPtrConstList)
{
    if (typeExprListStruct(type))
        parseListAssignmentStmt(umka, type, varPtrConstList);
    else
        parseSingleAssignmentStmt(umka, type, varPtrConstList);
}


// shortAssignmentStmt = designator ("+=" | "-=" | "*=" | "/=" | "%=" | "&=" | "|=" | "~=" | "<<=" | ">>=") expr.
static void parseShortAssignmentStmt(Umka *umka, const Type *type, TokenKind op)
{
    if (!typeStructured(type))
    {
        if (type->kind != TYPE_PTR || type->base->kind == TYPE_VOID)
            umka->error.handler(umka->error.context, "Left side cannot be assigned to");
        type = type->base;
    }

    // Duplicate designator and treat it as an expression
    genDup(&umka->gen);
    genDeref(&umka->gen, type->kind);

    const Type *leftType = type;
    const Type *rightType = type;
    parseExpr(umka, &rightType, NULL);

    // Keep "+=" for strings as is for better optimizations
    const TokenKind shortOp = (leftType->kind == TYPE_STR && op == TOK_PLUSEQ) ? op : lexShortAssignment(op);

    doApplyOperator(umka, &leftType, &rightType, NULL, NULL, shortOp, true, false);
    genAssign(&umka->gen, type);
}


// singleDeclAssignmentStmt = ident ":=" expr.
static void parseSingleDeclAssignmentStmt(Umka *umka, IdentName name, bool exported, bool constExpr)
{
    const Type *rightType = NULL;
    Const rightConstantBuf, *rightConstant = constExpr ? &rightConstantBuf : NULL;
    parseExpr(umka, &rightType, rightConstant);

    if (typeExprListStruct(rightType))
        umka->error.handler(umka->error.context, "1 expression expected but %d found", rightType->numItems);

    const Ident *ident = identAllocVar(&umka->idents, &umka->types, &umka->modules, &umka->blocks, name, rightType, exported);

    if (constExpr)              // Initialize global variable
        constAssign(&umka->consts, ident->ptr, rightConstant, rightType->kind, typeSize(&umka->types, rightType));
    else                        // Assign to variable
    {
        doPushVarPtr(umka, ident);
        genSwapAssign(&umka->gen, rightType);
    }
}


// listDeclAssignmentStmt = identList ":=" exprList.
static void parseListDeclAssignmentStmt(Umka *umka, IdentName *names, const bool *exported, int num, bool constExpr)
{
    const Type *rightListType = NULL;
    Const rightListConstantBuf, *rightListConstant = constExpr ? &rightListConstantBuf : NULL;
    parseExprList(umka, &rightListType, rightListConstant);

    const int numExpr = typeExprListStruct(rightListType) ? rightListType->numItems : 1;
    if (numExpr != num)
        umka->error.handler(umka->error.context, "%d expressions expected but %d found", num, numExpr);

    bool newVarFound = false;

    for (int i = 0; i < num; i++)
    {
        const Type *rightType = rightListType->field[i]->type;

        bool redecl = false;
        const Ident *ident = identFind(&umka->idents, &umka->modules, &umka->blocks, umka->blocks.module, names[i], NULL, false);
        if (ident && ident->kind == IDENT_VAR && ident->block == umka->blocks.item[umka->blocks.top].block)
        {
            // Redeclaration in the same block
            redecl = true;
            identSetUsed(ident);
        }
        else
        {
            // New variable
            newVarFound = true;
            ident = identAllocVar(&umka->idents, &umka->types, &umka->modules, &umka->blocks, names[i], rightType, exported[i]);
        }

        if (constExpr)              // Initialize global variable
        {
            Const rightConstantBuf = {.ptrVal = (char *)rightListConstant->ptrVal + rightListType->field[i]->offset};
            constDeref(&umka->consts, &rightConstantBuf, rightType->kind);

            if (redecl)
                doAssertImplicitTypeConv(umka, ident->type, &rightType, &rightConstantBuf);

            constAssign(&umka->consts, ident->ptr, &rightConstantBuf, ident->type->kind, typeSize(&umka->types, ident->type));
        }
        else                        // Assign to variable
        {
            genDup(&umka->gen);                                             // Duplicate expression list pointer
            genGetFieldPtr(&umka->gen, rightListType->field[i]->offset);    // Get expression pointer
            genDeref(&umka->gen, rightType->kind);                          // Get expression value

            if (redecl)
                doAssertImplicitTypeConv(umka, ident->type, &rightType, NULL);

            doPushVarPtr(umka, ident);
            genSwapAssign(&umka->gen, ident->type);  // Assign expression to variable
        }
    }

    if (!constExpr)
        genPop(&umka->gen);                                                 // Remove expression list pointer

    if (!newVarFound)
        umka->error.handler(umka->error.context, "No new variables declared");
}


// declAssignmentStmt = singleDeclAssignmentStmt | listDeclAssignmentStmt.
void parseDeclAssignmentStmt(Umka *umka, IdentName *names, const bool *exported, int num, bool constExpr)
{
    if (num > 1)
        parseListDeclAssignmentStmt(umka, names, exported, num, constExpr);
    else
        parseSingleDeclAssignmentStmt(umka, names[0], exported[0], constExpr);
}


// incDecStmt = designator ("++" | "--").
static void parseIncDecStmt(Umka *umka, const Type *type, TokenKind op)
{
    if (!typeStructured(type))
    {
        if (type->kind != TYPE_PTR || type->base->kind == TYPE_VOID)
            umka->error.handler(umka->error.context, "Left side cannot be assigned to");
        type = type->base;
    }

    typeAssertCompatible(&umka->types, umka->types.predecl.intType, type);
    genUnary(&umka->gen, op, type);
    lexNext(&umka->lex);
}


// simpleStmt = assignmentStmt | shortAssignmentStmt | incDecStmt | callStmt.
// callStmt   = designator.
static void parseSimpleStmt(Umka *umka, bool *isTerminating)
{
    *isTerminating = false;

    if (doShortVarDeclLookahead(umka))
        parseShortVarDecl(umka);
    else
    {
        const Type *type = NULL;
        bool isVar, isCall, isCompLit, isExitCall;
        parseDesignatorList(umka, &type, NULL, &isVar, &isCall, &isCompLit, &isExitCall);

        TokenKind op = umka->lex.tok.kind;

        if (typeExprListStruct(type) && !isCall && op != TOK_EQ)
            umka->error.handler(umka->error.context, "List assignment expected");

        if (op == TOK_EQ || lexShortAssignment(op) != TOK_NONE)
        {
            // Assignment
            if (!isVar || isCall || isCompLit)
                umka->error.handler(umka->error.context, "Left side cannot be assigned to");
            lexNext(&umka->lex);

            if (op == TOK_EQ)
                parseAssignmentStmt(umka, type, NULL);
            else
                parseShortAssignmentStmt(umka, type, op);
        }
        else if (op == TOK_PLUSPLUS || op == TOK_MINUSMINUS)
        {
            // Increment/decrement
            parseIncDecStmt(umka, type, op);
        }
        else
        {
            // Call
            if (!isCall)
                umka->error.handler(umka->error.context, "Assignment or function call expected");
            if (type->kind != TYPE_VOID)
                genPop(&umka->gen);  // Manually remove result

            *isTerminating = isExitCall;
        }
    }
}


// ifStmt = "if" [shortVarDecl ";"] expr block ["else" (ifStmt | block)].
static void parseIfStmt(Umka *umka, bool *isTerminating)
{
    lexEat(&umka->lex, TOK_IF);

    // Additional scope embracing shortVarDecl and statement body
    blocksEnter(&umka->blocks);

    // [shortVarDecl ";"]
    if (doShortVarDeclLookahead(umka))
    {
        parseShortVarDecl(umka);
        lexEat(&umka->lex, TOK_SEMICOLON);
    }

    // expr
    const Type *type = umka->types.predecl.boolType;
    parseExpr(umka, &type, NULL);
    typeAssertCompatible(&umka->types, umka->types.predecl.boolType, type);

    genIfCondEpilog(&umka->gen);

    // block
    bool isThenTerminating, isElseTerminating = false;
    parseBlock(umka, &isThenTerminating);

    // ["else" (ifStmt | block)]
    if (umka->lex.tok.kind == TOK_ELSE)
    {
        genElseProlog(&umka->gen);
        lexNext(&umka->lex);

        if (umka->lex.tok.kind == TOK_IF)
            parseIfStmt(umka, &isElseTerminating);
        else
            parseBlock(umka, &isElseTerminating);

        genIfElseEpilog(&umka->gen);
    }
    else
    {
        genIfEpilog(&umka->gen);
    }

    *isTerminating = isThenTerminating && isElseTerminating;

    // Additional scope embracing shortVarDecl and statement body
    identFree(&umka->idents, blocksCurrent(&umka->blocks));
    blocksLeave(&umka->blocks);
}


// exprCase = "case" expr {"," expr} ":" stmtList.
static void parseExprCase(Umka *umka, const Type *selectorType, ConstArray *existingConstants, bool *isTerminating)
{
    lexEat(&umka->lex, TOK_CASE);

    // expr {"," expr}
    int numCaseConstants = 0;

    while (1)
    {
        Const constant;
        const Type *type = selectorType;
        parseExpr(umka, &type, &constant);
        doAssertImplicitTypeConv(umka, selectorType, &type, &constant);

        if (typeOverflow(selectorType->kind, constant))
            umka->error.handler(umka->error.context, "Overflow of %s", typeKindSpelling(selectorType->kind));

        if (constArrayFind(&umka->consts, existingConstants, constant) >= 0)
            umka->error.handler(umka->error.context, "Duplicate case constant");
        constArrayAppend(existingConstants, constant);

        genCaseConstantCheck(&umka->gen, type, &constant);
        numCaseConstants++;

        if (umka->lex.tok.kind != TOK_COMMA)
            break;
        lexNext(&umka->lex);
    }

    // ":" stmtList
    lexEat(&umka->lex, TOK_COLON);

    genCaseBlockProlog(&umka->gen, numCaseConstants);

    // Additional scope embracing stmtList
    blocksEnter(&umka->blocks);

    parseStmtList(umka, isTerminating);

    // Additional scope embracing stmtList
    identFree(&umka->idents, blocksCurrent(&umka->blocks));
    blocksLeave(&umka->blocks);

    genCaseBlockEpilog(&umka->gen);
}


// typeCase = "case" type ":" stmtList.
static void parseTypeCase(Umka *umka, const char *concreteVarName, ConstArray *existingConcreteTypes, bool *isTerminating)
{
    lexEat(&umka->lex, TOK_CASE);

    // type
    const Type *concreteType = parseType(umka);
    if (concreteType->kind == TYPE_INTERFACE)
        umka->error.handler(umka->error.context, "Non-interface type expected");

    Const concreteTypeAsConst = {.ptrVal = (Type *)concreteType};
    if (constArrayFindEquivalentType(&umka->consts, existingConcreteTypes, concreteTypeAsConst) >= 0)
        umka->error.handler(umka->error.context, "Duplicate case type");
    constArrayAppend(existingConcreteTypes, concreteTypeAsConst);

    const Type *concretePtrType = concreteType;
    if (concreteType->kind != TYPE_PTR)
        concretePtrType = typeAddPtrTo(&umka->types, &umka->blocks, concreteType);

    genPushReg(&umka->gen, REG_SWITCH_EXPR);        // Get interface expression
    genAssertType(&umka->gen, concretePtrType);

    genDup(&umka->gen);                             // Duplicate expression converted to the concrete type
    genPushGlobalPtr(&umka->gen, NULL);
    genBinary(&umka->gen, TOK_NOTEQ, concretePtrType);

    genIfCondEpilog(&umka->gen);

    // ":" stmtList
    lexEat(&umka->lex, TOK_COLON);

    // Additional scope embracing stmtList
    blocksEnter(&umka->blocks);

    // Allocate and initialize concrete-type variable
    const Ident *concreteIdent = identAllocVar(&umka->idents, &umka->types, &umka->modules, &umka->blocks, concreteVarName, concreteType, false);
    identSetUsed(concreteIdent);                     // Do not warn about unused concrete variable

    if (concreteType->kind != TYPE_PTR)
        genDeref(&umka->gen, concreteType->kind);

    doPushVarPtr(umka, concreteIdent);
    genSwapAssign(&umka->gen, concreteType);

    parseStmtList(umka, isTerminating);

    // Additional scope embracing stmtList
    identFree(&umka->idents, blocksCurrent(&umka->blocks));
    blocksLeave(&umka->blocks);

    genElseProlog(&umka->gen);

    genPop(&umka->gen);                 // Remove duplicate interface expression
}


// default = "default" ":" stmtList.
static void parseDefault(Umka *umka, bool *isTerminating)
{
    lexEat(&umka->lex, TOK_DEFAULT);
    lexEat(&umka->lex, TOK_COLON);

    // Additional scope embracing stmtList
    blocksEnter(&umka->blocks);

    parseStmtList(umka, isTerminating);

    // Additional scope embracing stmtList
    identFree(&umka->idents, blocksCurrent(&umka->blocks));
    blocksLeave(&umka->blocks);
}


// exprSwitchStmt = "switch" [shortVarDecl ";"] expr "{" {exprCase} [default] "}".
static void parseExprSwitchStmt(Umka *umka, bool *isTerminating)
{
    lexEat(&umka->lex, TOK_SWITCH);

    // Additional scope embracing shortVarDecl and statement body
    blocksEnter(&umka->blocks);

    // [shortVarDecl ";"]
    if (doShortVarDeclLookahead(umka))
    {
        parseShortVarDecl(umka);
        lexEat(&umka->lex, TOK_SEMICOLON);
    }

    // expr
    const Type *type = NULL;
    parseExpr(umka, &type, NULL);
    if (!typeOrdinal(type))
        umka->error.handler(umka->error.context, "Ordinal type expected");

    genSwitchCondEpilog(&umka->gen);

    // "{" {exprCase} "}"
    lexEat(&umka->lex, TOK_LBRACE);

    int numCases = 0;
    bool areCasesTerminating = true, isDefaultTerminating = false;
    ConstArray existingConstants;
    constArrayAlloc(&existingConstants, &umka->storage, type);

    while (umka->lex.tok.kind == TOK_CASE)
    {
        bool isCaseTerminating;
        parseExprCase(umka, type, &existingConstants, &isCaseTerminating);
        areCasesTerminating = areCasesTerminating && isCaseTerminating;
        numCases++;
    }

    // [default]
    if (umka->lex.tok.kind == TOK_DEFAULT)
        parseDefault(umka, &isDefaultTerminating);
    else if (typeEnum(type))
    {
        for (int i = 0; i < type->numItems; i++)
            if (constArrayFind(&umka->consts, &existingConstants, type->enumConst[i]->val) < 0)
                umka->error.warningHandler(umka->error.context, NULL, "Missing case .%s", type->enumConst[i]->name);
    }

    // Enumerations are not range-checked, so even an exhaustive switch needs default to be terminating
    *isTerminating = areCasesTerminating && isDefaultTerminating;

    constArrayFree(&existingConstants);

    lexEat(&umka->lex, TOK_RBRACE);

    genSwitchEpilog(&umka->gen, numCases);

    // Additional scope embracing shortVarDecl and statement body
    identFree(&umka->idents, blocksCurrent(&umka->blocks));
    blocksLeave(&umka->blocks);
}


// typeSwitchStmt = "switch" ident ":=" "type" "(" expr ")" "{" {typeCase} [default] "}".
static void parseTypeSwitchStmt(Umka *umka, bool *isTerminating)
{
    lexEat(&umka->lex, TOK_SWITCH);

    // Additional scope embracing ident and statement body
    blocksEnter(&umka->blocks);

    // ident
    lexCheck(&umka->lex, TOK_IDENT);
    IdentName concreteVarName;
    strcpy(concreteVarName, umka->lex.tok.name);
    lexNext(&umka->lex);

    // ":=" "type" "("
    lexEat(&umka->lex, TOK_COLONEQ);
    lexEat(&umka->lex, TOK_TYPE);
    lexEat(&umka->lex, TOK_LPAR);

    // expr
    const Type *type = NULL;
    parseExpr(umka, &type, NULL);
    if (type->kind != TYPE_INTERFACE)
        umka->error.handler(umka->error.context, "Interface type expected");

    // ")"
    lexEat(&umka->lex, TOK_RPAR);

    genSwitchCondEpilog(&umka->gen);

    // "{" {typeCase} "}"
    lexEat(&umka->lex, TOK_LBRACE);

    int numCases = 0;
    bool areCasesTerminating = true, isDefaultTerminating = false;
    ConstArray existingConcreteTypes;
    constArrayAlloc(&existingConcreteTypes, &umka->storage, umka->types.predecl.ptrVoidType);

    while (umka->lex.tok.kind == TOK_CASE)
    {
        bool isCaseTerminating;
        parseTypeCase(umka, concreteVarName, &existingConcreteTypes, &isCaseTerminating);
        areCasesTerminating = areCasesTerminating && isCaseTerminating;
        numCases++;
    }

    // [default]
    if (umka->lex.tok.kind == TOK_DEFAULT)
        parseDefault(umka, &isDefaultTerminating);

    *isTerminating = areCasesTerminating && isDefaultTerminating;

    constArrayFree(&existingConcreteTypes);

    lexEat(&umka->lex, TOK_RBRACE);

    genSwitchEpilog(&umka->gen, numCases);

    // Additional scope embracing ident and statement body
    identFree(&umka->idents, blocksCurrent(&umka->blocks));
    blocksLeave(&umka->blocks);
}


// switchStmt = exprSwitchStmt | typeSwitchStmt.
static void parseSwitchStmt(Umka *umka, bool *isTerminating)
{
    if (doTypeSwitchStmtLookahead(umka))
        parseTypeSwitchStmt(umka, isTerminating);
    else
        parseExprSwitchStmt(umka, isTerminating);
}


typedef struct
{
    const Ident *indexIdent;
    TokenKind op;
    bool isDeferred;
} ForPostStmt;


// forHeader = [shortVarDecl ";"] expr [";" simpleStmt].
static void parseForHeader(Umka *umka, ForPostStmt *postStmt)
{
    // [shortVarDecl ";"]
    if (doShortVarDeclLookahead(umka))
    {
        parseShortVarDecl(umka);
        lexEat(&umka->lex, TOK_SEMICOLON);
    }

    genForCondProlog(&umka->gen);

    // expr
    const Type *type = umka->types.predecl.boolType;
    parseExpr(umka, &type, NULL);
    typeAssertCompatible(&umka->types, umka->types.predecl.boolType, type);

    // [";" simpleStmt]
    if (umka->lex.tok.kind == TOK_SEMICOLON || umka->lex.tok.kind == TOK_IMPLICIT_SEMICOLON)
    {
        lexNext(&umka->lex);

        if (doForPostIncDecStmtLookahead(umka))
        {
            // Special case: simpleStmt = ident ("++" | "--").
            genWhileCondEpilog(&umka->gen);

            postStmt->indexIdent = identAssertFind(&umka->idents, &umka->modules, &umka->blocks, umka->blocks.module, umka->lex.tok.name, NULL);

            if (postStmt->indexIdent->kind != IDENT_VAR)
                umka->error.handler(umka->error.context, "%s is not a variable", postStmt->indexIdent->name);           
            
            if (identIsOuterLocalVar(&umka->blocks, postStmt->indexIdent))
                umka->error.handler(umka->error.context, "%s is not specified as a captured variable", postStmt->indexIdent->name);

            typeAssertCompatible(&umka->types, umka->types.predecl.intType, postStmt->indexIdent->type);

            lexNext(&umka->lex);
            postStmt->op = umka->lex.tok.kind;

            lexNext(&umka->lex);
            postStmt->isDeferred = true;
        }
        else
        {
            // General case
            genForCondEpilog(&umka->gen);
            
            // Additional scope embracing simpleStmt (prevents a shortVarDecl in simpleStmt from being visible in the statement body)
            blocksEnter(&umka->blocks);

            bool isPostStmtTerminating;
            parseSimpleStmt(umka, &isPostStmtTerminating);

            // Additional scope embracing simpleStmt
            identFree(&umka->idents, blocksCurrent(&umka->blocks));
            blocksLeave(&umka->blocks);

            genForPostStmtEpilog(&umka->gen);

            postStmt->indexIdent = NULL;
            postStmt->op = TOK_NONE;
            postStmt->isDeferred = false;            
        }
    }
    else
    {
        // Special case: simpleStmt omitted - treat it as deferred
        genWhileCondEpilog(&umka->gen);

        postStmt->indexIdent = NULL;
        postStmt->op = TOK_NONE;
        postStmt->isDeferred = true;        
    }
}


// forInHeader = ident ["," ident ["^"]] "in" expr.
static void parseForInHeader(Umka *umka, ForPostStmt *postStmt)
{
    IdentName indexOrKeyName = {0}, itemName = {0};
    bool iterateByPtr = false;

    // ident ["," ident ["^"]] "in"
    lexCheck(&umka->lex, TOK_IDENT);
    strcpy(indexOrKeyName, umka->lex.tok.name);
    lexNext(&umka->lex);

    if (umka->lex.tok.kind == TOK_COMMA)
    {
        lexNext(&umka->lex);
        lexCheck(&umka->lex, TOK_IDENT);
        strcpy(itemName, umka->lex.tok.name);
        lexNext(&umka->lex);

        if (umka->lex.tok.kind == TOK_CARET)
        {
            iterateByPtr = true;
            lexNext(&umka->lex);
        }
    }

    lexEat(&umka->lex, TOK_IN);

    // expr
    const Type *collectionType = NULL;
    parseExpr(umka, &collectionType, NULL);

    // Implicit dereferencing: x in a^ == x in a
    if (collectionType->kind == TYPE_PTR)
    {
        genDeref(&umka->gen, collectionType->base->kind);
        collectionType = collectionType->base;
    }

    // Check collection type
    if (collectionType->kind != TYPE_ARRAY && collectionType->kind != TYPE_DYNARRAY && collectionType->kind != TYPE_MAP && collectionType->kind != TYPE_STR)
    {
        char typeBuf[DEFAULT_STR_LEN + 1];
        umka->error.handler(umka->error.context, "Expression of type %s is not iterable", typeSpelling(&umka->types, collectionType, typeBuf));
    }

    if (collectionType->kind == TYPE_STR && iterateByPtr)
        umka->error.handler(umka->error.context, "String is not iterable by pointer");

    // Declare variable for the collection length and assign len(expr) to it
    if (collectionType->kind == TYPE_ARRAY)
        genPushIntConst(&umka->gen, collectionType->numItems);
    else
    {
        genDup(&umka->gen);
        genCallBuiltin(&umka->gen, collectionType->kind, BUILTIN_LEN);
    }

    const Ident *lenIdent = identAllocVar(&umka->idents, &umka->types, &umka->modules, &umka->blocks, "#len", umka->types.predecl.intType, false);
    doPushVarPtr(umka, lenIdent);
    genSwapAssign(&umka->gen, lenIdent->type);

    const Ident *collectionIdent = NULL;
    if (itemName[0] != '\0' || collectionType->kind == TYPE_MAP)
    {
        // Declare variable for the collection and assign expr to it
        const Type *collectionIdentType = collectionType;
        if (collectionType->kind == TYPE_ARRAY)
            collectionIdentType = typeAddPtrTo(&umka->types, &umka->blocks, collectionType);    // Avoid copying the whole static array - use a pointer instead

        collectionIdent = identAllocVar(&umka->idents, &umka->types, &umka->modules, &umka->blocks, "#collection", collectionIdentType, false);
        doPushVarPtr(umka, collectionIdent);
        genSwapAssign(&umka->gen, collectionIdent->type);
    }
    else
    {
        // Remove expr
        genPop(&umka->gen);
    }

    // Declare variable for the collection index (for maps, it will be used for indexing keys() or keysvals())
    const char *indexName = (collectionType->kind == TYPE_MAP) ? "#index" : indexOrKeyName;
    
    postStmt->indexIdent = identAllocVar(&umka->idents, &umka->types, &umka->modules, &umka->blocks, indexName, umka->types.predecl.intType, false);
    postStmt->op = TOK_PLUSPLUS;
    postStmt->isDeferred = true;

    identSetUsed(postStmt->indexIdent);                    // Do not warn about unused index
    doZeroVar(umka, postStmt->indexIdent);

    const Ident *keyIdent = NULL, *keysValsIdent = NULL;
    if (collectionType->kind == TYPE_MAP)
    {
        // Declare variable for the map key
        keyIdent = identAllocVar(&umka->idents, &umka->types, &umka->modules, &umka->blocks, indexOrKeyName, typeMapKey(collectionType), false);
        identSetUsed(keyIdent);                            // Do not warn about unused key

        // Declare variable for the map keys, each followed by the item pointer if the item is needed
        Type *keysValsType = typeAdd(&umka->types, &umka->blocks, TYPE_DYNARRAY);

        if (itemName[0] != '\0')
        {
            Type *pairType = typeAdd(&umka->types, &umka->blocks, TYPE_STRUCT);
            typeAddField(&umka->types, pairType, typeMapKey(collectionType), "#key");
            typeAddField(&umka->types, pairType, collectionType->base->field[MAP_NODE_FIELD_DATA]->type, "#data");
            typeSetBase(keysValsType, pairType);
        }
        else
        {
            typeSetBase(keysValsType, typeMapKey(collectionType));
        }

        keysValsIdent = identAllocVar(&umka->idents, &umka->types, &umka->modules, &umka->blocks, "#keysvals", keysValsType, false);

        // Call keysvals() or keys()
        const int resultOffset = identAllocStack(&umka->idents, &umka->types, &umka->blocks, keysValsType);
        doPushVarPtr(umka, collectionIdent);        // Map
        genPushLocalPtr(&umka->gen, resultOffset);  // Pointer to result (hidden parameter)
        genCallTypedBuiltin(&umka->gen, keysValsType, (itemName[0] != '\0') ? BUILTIN_KEYSVALS : BUILTIN_KEYS);

        // Assign map keys
        doPushVarPtr(umka, keysValsIdent);
        genSwapAssign(&umka->gen, keysValsType);
    }

    const Ident *itemIdent = NULL;
    if (itemName[0] != '\0')
    {
        // Declare variable for the collection item
        const Type *itemType = NULL;

        if (collectionType->kind == TYPE_MAP)
            itemType = typeMapItem(collectionType);
        else if (collectionType->kind == TYPE_STR)
            itemType = umka->types.predecl.charType;
        else
            itemType = collectionType->base;

        if (iterateByPtr)
            itemType = typeAddPtrTo(&umka->types, &umka->blocks, itemType);

        itemIdent = identAllocVar(&umka->idents, &umka->types, &umka->modules, &umka->blocks, itemName, itemType, false);
    }

    genWhileCondProlog(&umka->gen);

    // Implicit conditional expression: #index < #len
    doPushVarPtr(umka, postStmt->indexIdent);
    genDeref(&umka->gen, TYPE_INT);
    doPushVarPtr(umka, lenIdent);
    genDeref(&umka->gen, TYPE_INT);
    genBinary(&umka->gen, TOK_LESS, umka->types.predecl.intType);

    genWhileCondEpilog(&umka->gen);

    if (collectionType->kind == TYPE_MAP)
    {
        // Assign key = #keysvals[#index], or #keysvals[#index].#key, which is at offset 0
        doPushVarPtr(umka, keysValsIdent);
        doPushVarPtr(umka, postStmt->indexIdent);
        genDeref(&umka->gen, TYPE_INT);
        genGetDynArrayPtr(&umka->gen);
        genDeref(&umka->gen, keyIdent->type->kind);

        doPushVarPtr(umka, keyIdent);
        genSwapAssign(&umka->gen, keyIdent->type);
    }

    // Assign collection item
    if (itemIdent)
    {
        // For maps, the item is accessed through #keysvals[#index].#data
        const Ident *itemsIdent = (collectionType->kind == TYPE_MAP) ? keysValsIdent : collectionIdent;
        doPushVarPtr(umka, itemsIdent);
        genDeref(&umka->gen, itemsIdent->type->kind);

        // Push item index
        doPushVarPtr(umka, postStmt->indexIdent);
        genDeref(&umka->gen, TYPE_INT);

        switch (collectionType->kind)
        {
            case TYPE_ARRAY:     genGetArrayPtr(&umka->gen, typeSize(&umka->types, collectionType->base), collectionType->numItems); break;
            case TYPE_DYNARRAY:  genGetDynArrayPtr(&umka->gen);                                                                      break;
            case TYPE_STR:       genGetArrayPtr(&umka->gen, typeSize(&umka->types, umka->types.predecl.charType), INT_MAX);                        break; // No range checking
            case TYPE_MAP:
            {
                const Field *dataField = typeAssertFindField(&umka->types, keysValsIdent->type->base, "#data", NULL);
                genGetDynArrayPtr(&umka->gen);
                genGetFieldPtr(&umka->gen, dataField->offset);
                genDeref(&umka->gen, TYPE_PTR);
                break;
            }
            default:             break;
        }

        // Get collection item value
        if (!iterateByPtr)
            genDeref(&umka->gen, itemIdent->type->kind);

        // Assign collection item to iteration variable
        doPushVarPtr(umka, itemIdent);
        genSwapAssign(&umka->gen, itemIdent->type);
    }
}


// forStmt = "for" (forHeader | forInHeader) block.
static void parseForStmt(Umka *umka)
{
    lexEat(&umka->lex, TOK_FOR);

    // Additional scope embracing shortVarDecl in forHeader/forEachHeader and statement body
    blocksEnter(&umka->blocks);

    // 'break'/'continue' prologs
    Gotos breaks, *outerBreaks = umka->gen.breaks;
    umka->gen.breaks = &breaks;
    genGotosProlog(&umka->gen, umka->gen.breaks, blocksCurrent(&umka->blocks));

    Gotos continues, *outerContinues = umka->gen.continues;
    umka->gen.continues = &continues;
    genGotosProlog(&umka->gen, umka->gen.continues, blocksCurrent(&umka->blocks));

    ForPostStmt deferredPostStmt = {0};

    Lexer lookaheadLex = umka->lex;
    lexNext(&lookaheadLex);

    if (!doShortVarDeclLookahead(umka) && (lookaheadLex.tok.kind == TOK_COMMA || lookaheadLex.tok.kind == TOK_IN))
        parseForInHeader(umka, &deferredPostStmt);
    else
        parseForHeader(umka, &deferredPostStmt);

    // block
    bool isBodyTerminating;
    parseBlock(umka, &isBodyTerminating);

    // 'continue' epilog
    genGotosEpilog(&umka->gen, umka->gen.continues);
    umka->gen.continues = outerContinues;

    // simpleStmt, if deferred
    if (deferredPostStmt.isDeferred)
    {
        if (deferredPostStmt.indexIdent)
        {
            doPushVarPtr(umka, deferredPostStmt.indexIdent);
            genUnary(&umka->gen, deferredPostStmt.op, deferredPostStmt.indexIdent->type);            
        }
        genWhileEpilog(&umka->gen);
    }
    else
    {
        genForEpilog(&umka->gen);        
    }

    // 'break' epilog
    genGotosEpilog(&umka->gen, umka->gen.breaks);
    umka->gen.breaks = outerBreaks;

    // Additional scope embracing shortVarDecl in forHeader/forInHeader and statement body
    identFree(&umka->idents, blocksCurrent(&umka->blocks));
    blocksLeave(&umka->blocks);
}


// breakStmt = "break".
static void parseBreakStmt(Umka *umka)
{
    lexEat(&umka->lex, TOK_BREAK);

    if (!umka->gen.breaks)
        umka->error.handler(umka->error.context, "No loop to break");

    genGotosAddStub(&umka->gen, umka->gen.breaks);
}


// continueStmt = "continue".
static void parseContinueStmt(Umka *umka)
{
    lexEat(&umka->lex, TOK_CONTINUE);

    if (!umka->gen.continues)
        umka->error.handler(umka->error.context, "No loop to continue");

    genGotosAddStub(&umka->gen, umka->gen.continues);
}


// returnStmt = "return" [exprList].
static void parseReturnStmt(Umka *umka, bool *isTerminating)
{
    lexEat(&umka->lex, TOK_RETURN);
    *isTerminating = true;

    // Get function signature
    const Signature *sig = NULL;
    for (int i = umka->blocks.top; i >= 1; i--)
        if (umka->blocks.item[i].fn)
        {
            sig = umka->blocks.item[i].fn->type->sig;
            break;
        }

    if (!sig)
        umka->error.handler(umka->error.context, "Function block not found");

    const Type *type = sig->resultType;
    if (umka->lex.tok.kind != TOK_SEMICOLON && umka->lex.tok.kind != TOK_IMPLICIT_SEMICOLON && umka->lex.tok.kind != TOK_RBRACE)
        parseExprList(umka, &type, NULL);
    else
        type = umka->types.predecl.voidType;

    doAssertImplicitTypeConv(umka, sig->resultType, &type, NULL);

    // Check non-64-bit ordinal and real types for overflow
    if (sig->resultType->kind != type->kind && typeNarrow(sig->resultType))
        genAssertRange(&umka->gen, sig->resultType->kind, type);

    // Save result (to REG_RESULT for scalar types, to #result for structured types)
    if (typeStructured(sig->resultType))
    {
        const Ident *result = identAssertFind(&umka->idents, &umka->modules, &umka->blocks, umka->blocks.module, "#result", NULL);
        doPushVarPtr(umka, result);
        genDeref(&umka->gen, TYPE_PTR);
        genSwapAssign(&umka->gen, sig->resultType);
    }
    else if (sig->resultType->kind != TYPE_VOID)
        genPopReg(&umka->gen, REG_RESULT);

    genGotosAddStub(&umka->gen, umka->gen.returns);
}


// stmt = decl | block | simpleStmt | ifStmt | switchStmt | forStmt | breakStmt | continueStmt | returnStmt.
static void parseStmt(Umka *umka, bool *isTerminating)
{
    if (doFnDeclLookahead(umka))
        umka->error.handler(umka->error.context, "Nested functions should be declared as variables");

    *isTerminating = false;

    switch (umka->lex.tok.kind)
    {
        case TOK_TYPE:
        case TOK_CONST:
        case TOK_VAR:       parseDecl(umka);                        break;
        case TOK_LBRACE:    parseBlock(umka, isTerminating);        break;
        case TOK_IDENT:
        case TOK_CARET:
        case TOK_WEAK:
        case TOK_LBRACKET:
        case TOK_STRUCT:
        case TOK_INTERFACE:
        case TOK_MAP:
        case TOK_FN:        parseSimpleStmt(umka, isTerminating);   break;
        case TOK_IF:        parseIfStmt(umka, isTerminating);       break;
        case TOK_SWITCH:    parseSwitchStmt(umka, isTerminating);   break;
        case TOK_FOR:       parseForStmt(umka);                     break;
        case TOK_BREAK:     parseBreakStmt(umka);                   break;
        case TOK_CONTINUE:  parseContinueStmt(umka);                break;
        case TOK_RETURN:    parseReturnStmt(umka, isTerminating);   break;

        default: break;
    }
}


// stmtList = Stmt {";" Stmt}.
static void parseStmtList(Umka *umka, bool *isTerminating)
{
    *isTerminating = false;
    bool isUnreachableReported = false;

    while (1)
    {
        if (*isTerminating && !isUnreachableReported && !doEmptyStmtLookahead(umka))
        {
            umka->error.warningHandler(umka->error.context, NULL, "Unreachable code");
            isUnreachableReported = true;
        }

        bool isStmtTerminating;
        parseStmt(umka, &isStmtTerminating);
        *isTerminating = *isTerminating || isStmtTerminating;

        if (umka->lex.tok.kind != TOK_SEMICOLON && umka->lex.tok.kind != TOK_IMPLICIT_SEMICOLON)
            break;
        lexNext(&umka->lex);
    };
}


// block = "{" StmtList "}".
static void parseBlock(Umka *umka, bool *isTerminating)
{
    lexEat(&umka->lex, TOK_LBRACE);
    blocksEnter(&umka->blocks);

    parseStmtList(umka, isTerminating);

    identFree(&umka->idents, blocksCurrent(&umka->blocks));
    blocksLeave(&umka->blocks);

    lexEat(&umka->lex, TOK_RBRACE);
}


// fnBlock = block.
void parseFnBlock(Umka *umka, Ident *fn, const Type *upvaluesStructType)
{
    lexEat(&umka->lex, TOK_LBRACE);
    blocksEnterFn(&umka->blocks, fn);

    const char *prevDebugFnName = umka->lex.debug->fnName;

    if (fn->kind == IDENT_CONST && fn->type->kind == TYPE_FN && fn->block == 0)
    {
        if (fn->type->sig->isMethod)
            umka->lex.debug->fnName = identMethodNameWithRcv(&umka->idents, fn);
        else
            umka->lex.debug->fnName = fn->name;
    }
    else
        umka->lex.debug->fnName = "<unknown>";

    if (fn->prototypeOffset >= 0)
    {
        genEntryPoint(&umka->gen, fn->prototypeOffset);
        fn->prototypeOffset = -1;
    }

    genEnterFrameStub(&umka->gen);

    // Formal parameters
    for (int i = 0; i < fn->type->sig->numParams; i++)
        identAllocParam(&umka->idents, &umka->types, &umka->modules, &umka->blocks, fn->type->sig, i);

    // Upvalues
    if (upvaluesStructType)
    {
        // Extract upvalues structure from the "any" interface
        const Ident *upvaluesParamIdent = identAssertFind(&umka->idents, &umka->modules, &umka->blocks, umka->blocks.module, "#upvalues", NULL);
        const Type *upvaluesParamType = upvaluesParamIdent->type;

        doPushVarPtr(umka, upvaluesParamIdent);
        genDeref(&umka->gen, upvaluesParamIdent->type->kind);
        doExplicitTypeConv(umka, upvaluesStructType, &upvaluesParamType, NULL);

        // Copy upvalue structure fields to new local variables
        for (int i = 0; i < upvaluesStructType->numItems; i++)
        {
            const Field *upvalue = upvaluesStructType->field[i];

            genDup(&umka->gen);
            genGetFieldPtr(&umka->gen, upvalue->offset);
            genDeref(&umka->gen, upvalue->type->kind);

            const Ident *upvalueIdent = identAllocVar(&umka->idents, &umka->types, &umka->modules, &umka->blocks, upvalue->name, upvalue->type, false);
            doPushVarPtr(umka, upvalueIdent);

            genSwapAssign(&umka->gen, upvalue->type);
        }

        genPop(&umka->gen);
    }

    // 'break'/'continue'/'return' prologs
    Gotos *outerBreaks = umka->gen.breaks;
    umka->gen.breaks = NULL;

    Gotos *outerContinues = umka->gen.continues;
    umka->gen.continues = NULL;

    Gotos returns, *outerReturns = umka->gen.returns;
    umka->gen.returns = &returns;
    genGotosProlog(&umka->gen, umka->gen.returns, blocksCurrent(&umka->blocks));

    // Additional scope embracing StmtList
    blocksEnter(&umka->blocks);

    // StmtList
    bool isTerminating;
    parseStmtList(umka, &isTerminating);

    // Additional scope embracing StmtList
    identFree(&umka->idents, blocksCurrent(&umka->blocks));
    blocksLeave(&umka->blocks);

    // 'return'/'continue'/'break' epilogs
    genGotosEpilog(&umka->gen, umka->gen.returns);
    umka->gen.returns = outerReturns;
    umka->gen.continues = outerContinues;
    umka->gen.breaks = outerBreaks;

    identFree(&umka->idents, blocksCurrent(&umka->blocks));

    const int64_t localVarSlots = align(umka->blocks.item[umka->blocks.top].localVarSize, sizeof(Slot)) / sizeof(Slot);
    const StackFrameLayout *layout = typeMakeStackFrameLayout(&umka->types, fn->type->sig, localVarSlots);
    
    genLeaveFrameFixup(&umka->gen, layout);
    genReturn(&umka->gen, layout->numParamSlots);

    umka->lex.debug->fnName = prevDebugFnName;

    blocksLeave(&umka->blocks);
    lexEat(&umka->lex, TOK_RBRACE);

    if (!isTerminating && fn->type->sig->resultType->kind != TYPE_VOID)
        umka->error.handler(umka->error.context, "Function must return a value");
}


// fnPrototype = .
void parseFnPrototype(Umka *umka, Ident *fn)
{
    fn->prototypeOffset = fn->offset;
    genNop(&umka->gen);
}

