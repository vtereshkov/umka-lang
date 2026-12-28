#define __USE_MINGW_ANSI_STDIO 1

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <setjmp.h>
#include <ctype.h>
#include <float.h>
#include <math.h>

#include "umka_opencl.h"


// Translates the bytecode of a gpu::Kernel closure into OpenCL C by executing it symbolically on a stack of C expressions.
// Statements are emitted where the VM writes to memory or jumps, jump targets become labels. Captured scalars and dynamic arrays
// of scalars or pointers to them become the kernel arguments. The run-time checks of the VM are kept. Anything else is refused


enum
{
    MAX_STACK  = 64,
    MAX_PASSES = 32,
    MAX_FACTS  = 16
};


enum
{
    PREC_COND = 3, PREC_OROR, PREC_ANDAND, PREC_BITOR, PREC_BITXOR, PREC_BITAND, PREC_EQ, PREC_REL, PREC_SHIFT, PREC_ADD, PREC_MUL,
    PREC_UNARY, PREC_PRIMARY
};


typedef enum
{
    VAL_EXPR,
    VAL_LOCAL_PTR,
    VAL_ITEM_PTR,
    VAL_ARRAY,
    VAL_UPVALUES_ANY,           // The #upvalues parameter
    VAL_UPVALUES,               // Address of the captured variables, or of one of them
    VAL_CAPTURE,                // Captured variable being copied to a local variable
    VAL_UNSUPPORTED             // Refused if used
} ValueKind;


typedef struct
{
    ValueKind kind;
    TypeKind type;
    const char *text;           // C expression, the index of an item, or why the value is unsupported
    int prec;
    bool isConst;
    Const val;
    bool stable;                // Independent of the variables the kernel can assign
    bool hasChecks;             // Can fail at run time
    bool hasRange;
    int64_t min, max;
    TypeKind fitsType;          // For reals: known to be in the range of this type
    int offset;                 // Of a local variable or a captured variable
    int capture;
    int line;
    bool checked;
    bool mayBeNull;             // For arrays referred to by pointers
    bool isLen;
    bool bounds;                // A comparison that is true if the local variable at offset is an index of the captured array
} Value;


typedef struct
{
    const char *text;
    int prec;
} Code;


// C variable: a local variable, the work-item index, a temporary, a block entry value or a register
typedef struct
{
    const char *name;
    TypeKind type;
    int offset;
    bool isLocal, isParam;
    bool typeFromConst;         // Entry value type inferred only from constants
    bool mayBeNegative;         // Not only assigned non-negative values and incremented
    int lenOf;                  // 1 + the captured array whose length is the only value assigned, 0 if not assigned, or -1
} Var;


// Local variable holding a captured variable or a copy of it
typedef enum
{
    ALIAS_SCALAR,
    ALIAS_ARRAY,
    ALIAS_ARRAY_PTR,
    ALIAS_UNSUPPORTED
} AliasKind;


typedef struct
{
    AliasKind kind;
    int offset, size;
    int capture;
    const char *spelling;
} Alias;


typedef struct
{
    int depth;
    Value value[];
} BlockState;


typedef struct
{
    char *data;
    int len, capacity;
} Text;


typedef struct tagChunk
{
    struct tagChunk *next;
    int64_t data[];
} Chunk;


typedef struct
{
    Umka *umka;
    const Instruction *code;
    const DebugInfo *debug;
    int entry, end, ip;
    int indexOffset, upvaluesOffset;

    bool *reachable, *isTarget, *isLeader;
    int *numPreds;

    // Kept between passes
    Var *vars;
    int numVars, capacityVars;
    bool varsChanged;
    Capture *captures;
    const char **captureNames;
    int numCaptures, capacityCaptures;

    // Reset for each pass
    bool emitting;
    Value stack[MAX_STACK];
    int top;
    BlockState **state;
    int carriedTo;
    int numTemps;
    Value reg[NUM_REGS];
    bool regSet[NUM_REGS];
    struct {int offset, capture;} facts[MAX_FACTS];     // Local variables known to be indices of captured arrays
    int numFacts;
    Alias *aliases;
    int numAliases, capacityAliases;
    const Type *upvaluesType;
    Text body;
    int indent;

    Chunk *chunks;
    jmp_buf jmp;
    const char *error;
} Decompiler;


static void *openclAlloc(Decompiler *dec, size_t size)
{
    Chunk *chunk = calloc(1, sizeof(Chunk) + size);
    if (!chunk)
    {
        dec->error = "Out of memory in kernel translation";
        longjmp(dec->jmp, 1);
    }

    chunk->next = dec->chunks;
    dec->chunks = chunk;
    return chunk->data;
}


static const char *openclVFormat(Decompiler *dec, const char *fmt, va_list args)
{
    va_list copy;
    va_copy(copy, args);
    const int len = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);

    char *buf = openclAlloc(dec, len + 1);
    vsnprintf(buf, len + 1, fmt, args);
    return buf;
}


static const char *openclFormat(Decompiler *dec, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    const char *str = openclVFormat(dec, fmt, args);
    va_end(args);
    return str;
}


static void openclRefuse(Decompiler *dec, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    const char *msg = openclVFormat(dec, fmt, args);
    va_end(args);

    const DebugInfo *debug = &dec->debug[dec->ip];
    dec->error = openclFormat(dec, "%s in kernel at %s (%d)", msg, debug->fileName, debug->line);
    longjmp(dec->jmp, 1);
}


static void *openclGrow(Decompiler *dec, void *items, int *capacity, int count, int itemSize)
{
    if (count < *capacity)
        return items;

    const int newCapacity = 2 * *capacity + 16;
    void *newItems = realloc(items, newCapacity * itemSize);
    if (!newItems)
        openclRefuse(dec, "Out of memory");

    *capacity = newCapacity;
    return newItems;
}


static void openclTextAppend(Decompiler *dec, Text *text, const char *str)
{
    const int len = strlen(str);
    if (text->len + len + 1 > text->capacity)
    {
        const int capacity = 2 * (text->len + len + 1) + 256;
        char *data = realloc(text->data, capacity);
        if (!data)
            openclRefuse(dec, "Out of memory");

        text->data = data;
        text->capacity = capacity;
    }

    memcpy(text->data + text->len, str, len + 1);
    text->len += len;
}


static void openclEmit(Decompiler *dec, const char *fmt, ...)
{
    if (!dec->emitting)
        return;

    va_list args;
    va_start(args, fmt);
    const char *str = openclVFormat(dec, fmt, args);
    va_end(args);

    openclTextAppend(dec, &dec->body, openclFormat(dec, "%*s%s\n", 4 * dec->indent, "", str));
}


static bool openclIsScalar(TypeKind kind)
{
    switch (kind)
    {
        case TYPE_INT8:   case TYPE_INT16:  case TYPE_INT32:  case TYPE_INT:
        case TYPE_UINT8:  case TYPE_UINT16: case TYPE_UINT32: case TYPE_UINT:
        case TYPE_BOOL:   case TYPE_CHAR:   case TYPE_REAL32: case TYPE_REAL:   return true;
        default:                                                                return false;
    }
}


static bool openclIsReal(TypeKind kind)
{
    return kind == TYPE_REAL32 || kind == TYPE_REAL;
}


// The VM computes with int64_t for all ordinal types except uint, and with double for all real types. Kernels compute with float for real32
static TypeKind openclRepOf(TypeKind kind)
{
    return (kind == TYPE_UINT || kind == TYPE_REAL32 || kind == TYPE_REAL) ? kind : TYPE_INT;
}


// 'real' is float on devices without FP64. 'bool' is not allowed in OpenCL buffers and arguments
static const char *openclCType(TypeKind kind)
{
    switch (kind)
    {
        case TYPE_INT8:     return "char";
        case TYPE_INT16:    return "short";
        case TYPE_INT32:    return "int";
        case TYPE_INT:      return "long";
        case TYPE_UINT8:    return "uchar";
        case TYPE_UINT16:   return "ushort";
        case TYPE_UINT32:   return "uint";
        case TYPE_UINT:     return "ulong";
        case TYPE_BOOL:     return "uchar";
        case TYPE_CHAR:     return "uchar";
        case TYPE_REAL32:   return "float";
        case TYPE_REAL:     return "umka_real";
        default:            return "void";
    }
}


static int openclCSize(TypeKind kind)
{
    switch (kind)
    {
        case TYPE_INT8:  case TYPE_UINT8:  case TYPE_BOOL:   case TYPE_CHAR:   return 1;
        case TYPE_INT16: case TYPE_UINT16:                                     return 2;
        case TYPE_INT32: case TYPE_UINT32: case TYPE_REAL32:                   return 4;
        default:                                                               return 8;
    }
}


// The values of a type as int64_t, as in typeConvOverflow()
static bool openclIntRange(TypeKind kind, int64_t *min, int64_t *max)
{
    switch (kind)
    {
        case TYPE_INT8:     *min = INT8_MIN;    *max = INT8_MAX;    return true;
        case TYPE_INT16:    *min = INT16_MIN;   *max = INT16_MAX;   return true;
        case TYPE_INT32:    *min = INT32_MIN;   *max = INT32_MAX;   return true;
        case TYPE_UINT8:
        case TYPE_CHAR:     *min = 0;           *max = UINT8_MAX;   return true;
        case TYPE_UINT16:   *min = 0;           *max = UINT16_MAX;  return true;
        case TYPE_UINT32:   *min = 0;           *max = UINT32_MAX;  return true;
        case TYPE_BOOL:     *min = 0;           *max = 1;           return true;
        case TYPE_INT:
        case TYPE_UINT:     *min = INT64_MIN;   *max = INT64_MAX;   return true;
        default:                                                    return false;
    }
}


static const char *openclCheckedType(TypeKind kind)
{
    switch (kind)
    {
        case TYPE_INT8:     return "INT8";
        case TYPE_INT16:    return "INT16";
        case TYPE_INT32:    return "INT32";
        case TYPE_INT:      return "INT";
        case TYPE_UINT8:    return "UINT8";
        case TYPE_UINT16:   return "UINT16";
        case TYPE_UINT32:   return "UINT32";
        case TYPE_UINT:     return "UINT";
        case TYPE_BOOL:     return "BOOL";
        case TYPE_CHAR:     return "CHAR";
        default:            return "NONE";
    }
}


static Value openclExpr(TypeKind type, const char *text, int prec, bool stable, bool hasChecks)
{
    return (Value){.kind = VAL_EXPR, .type = type, .text = text, .prec = prec, .stable = stable, .hasChecks = hasChecks};
}


static Value openclConstant(TypeKind type, Const val)
{
    return (Value){.kind = VAL_EXPR, .type = type, .isConst = true, .val = val, .prec = PREC_PRIMARY, .stable = true};
}


static Value openclLocalPtr(int offset)
{
    return (Value){.kind = VAL_LOCAL_PTR, .offset = offset, .stable = true};
}


static Value openclArrayRef(int capture, bool mayBeNull)
{
    return (Value){.kind = VAL_ARRAY, .capture = capture, .stable = true, .mayBeNull = mayBeNull};
}


static Value openclUnsupported(const char *why)
{
    return (Value){.kind = VAL_UNSUPPORTED, .text = why, .stable = true};
}


static void openclPush(Decompiler *dec, Value value)
{
    if (dec->top >= MAX_STACK)
        openclRefuse(dec, "Expression is too complex");
    dec->stack[dec->top++] = value;
}


static Value openclPop(Decompiler *dec)
{
    if (dec->top <= 0)
        openclRefuse(dec, "Internal error: stack underflow");
    return dec->stack[--dec->top];
}


static void openclUnsupportedValue(Decompiler *dec, const Value *value)
{
    switch (value->kind)
    {
        case VAL_UNSUPPORTED:   openclRefuse(dec, "%s", value->text);
        case VAL_ARRAY:     openclRefuse(dec, "Dynamic arrays can only be indexed or passed to len()");
        case VAL_LOCAL_PTR:
        case VAL_ITEM_PTR:  openclRefuse(dec, "Pointers and structures are not supported");
        default:            openclRefuse(dec, "Captured variables can only be used directly");
    }
}


static Value openclPopExpr(Decompiler *dec)
{
    Value value = openclPop(dec);
    if (value.kind != VAL_EXPR)
        openclUnsupportedValue(dec, &value);
    return value;
}


static const char *openclLiteral(Decompiler *dec, const Value *value, TypeKind rep)
{
    if (openclIsReal(rep))
    {
        const double x = openclIsReal(value->type) ? value->val.realVal : value->type == TYPE_UINT ? (double)value->val.uintVal : (double)value->val.intVal;

        if (isnan(x))
            return "NAN";
        if (isinf(x))
            return x > 0 ? "INFINITY" : "(-INFINITY)";

        char buf[64];
        snprintf(buf, sizeof(buf), rep == TYPE_REAL32 ? "%.9g" : "%.17g", fabs(x));
        if (!strpbrk(buf, ".e"))
            strcat(buf, ".0");

        const char *text = rep == TYPE_REAL32 ? openclFormat(dec, "%sf", buf) : openclFormat(dec, "UMKA_R(%s)", buf);
        return signbit(x) ? openclFormat(dec, "(-%s)", text) : text;
    }

    if (openclIsReal(value->type))
        openclRefuse(dec, "Internal error: real constant in an integer expression");

    if (rep == TYPE_UINT)
        return openclFormat(dec, "%lluUL", (unsigned long long)value->val.uintVal);

    const int64_t x = value->val.intVal;
    if (x == INT64_MIN)
        return "(-9223372036854775807L - 1)";

    const char *text = openclFormat(dec, "%lldL", (long long)(x < 0 ? -x : x));
    return x < 0 ? openclFormat(dec, "(-%s)", text) : text;
}


static const char *openclIntLiteral(Decompiler *dec, int64_t x)
{
    const Value value = openclConstant(TYPE_INT, (Const){.intVal = x});
    return openclLiteral(dec, &value, TYPE_INT);
}


// A unary operand must not start with a sign, so that two signs do not become ++ or --
static const char *openclOperand(Decompiler *dec, Code code, int minPrec)
{
    const bool sign = minPrec >= PREC_UNARY && (code.text[0] == '-' || code.text[0] == '+');
    return (code.prec < minPrec || sign) ? openclFormat(dec, "(%s)", code.text) : code.text;
}


// The value converted to the representation rep, or as is for TYPE_NONE
static Code openclCode(Decompiler *dec, const Value *value, TypeKind rep)
{
    if (value->kind != VAL_EXPR)
        openclUnsupportedValue(dec, value);

    if (value->isConst)
        return (Code){openclLiteral(dec, value, rep == TYPE_NONE ? openclRepOf(value->type) : rep), PREC_PRIMARY};

    if (rep == TYPE_NONE || rep == value->type)
        return (Code){value->text, value->prec};

    if (openclIsReal(rep) != openclIsReal(value->type))
        openclRefuse(dec, "Internal error: conversion between integer and real types");

    return (Code){openclFormat(dec, "(%s)%s", openclCType(rep), openclOperand(dec, (Code){value->text, value->prec}, PREC_UNARY)), PREC_UNARY};
}


// C promotes integers narrower than int to int and mixes signed and unsigned types, but the VM computes with 64 bits
static Code openclBinaryOperand(Decompiler *dec, const Value *value, const Value *other, TypeKind rep, bool comparison)
{
    if (value->isConst || value->type == rep)
        return openclCode(dec, value, rep);

    if ((rep == TYPE_INT || rep == TYPE_REAL) && !other->isConst && other->type == rep)
        return openclCode(dec, value, TYPE_NONE);

    const bool isUnsigned = value->type == TYPE_UINT32 || value->type == TYPE_UINT;
    const bool otherUnsigned = !other->isConst && (other->type == TYPE_UINT32 || other->type == TYPE_UINT);

    if (comparison && rep == TYPE_INT && !isUnsigned && !otherUnsigned)
        return openclCode(dec, value, TYPE_NONE);

    return openclCode(dec, value, rep);
}


static Var *openclFindVar(Decompiler *dec, const char *name)
{
    for (int i = 0; i < dec->numVars; i++)
        if (strcmp(dec->vars[i].name, name) == 0)
            return &dec->vars[i];
    return NULL;
}


static Var *openclAddVar(Decompiler *dec, Var var)
{
    dec->vars = openclGrow(dec, dec->vars, &dec->capacityVars, dec->numVars, sizeof(Var));
    dec->vars[dec->numVars] = var;
    dec->varsChanged = true;
    return &dec->vars[dec->numVars++];
}


static const Alias *openclFindAlias(Decompiler *dec, int offset, int size)
{
    for (int i = 0; i < dec->numAliases; i++)
    {
        const Alias *alias = &dec->aliases[i];
        if (offset < alias->offset + alias->size && alias->offset < offset + size)
        {
            if (alias->kind == ALIAS_UNSUPPORTED)
                openclRefuse(dec, "Captured variable %s is not supported", alias->spelling);
            if (offset != alias->offset)
                openclRefuse(dec, "Captured variables can only be used directly");
            return alias;
        }
    }
    return NULL;
}


// Local variables are distinguished by their offsets. Umka does not reuse them within a function
static const Var *openclLocalVar(Decompiler *dec, int offset, TypeKind type)
{
    for (int i = 0; i < dec->numVars; i++)
    {
        const Var *var = &dec->vars[i];
        if (!var->isLocal)
            continue;

        if (var->offset == offset && var->type == type)
            return var;

        if (offset < var->offset + openclCSize(var->type) && var->offset < offset + openclCSize(type))
            openclRefuse(dec, "Reinterpreting variables is not supported");
    }

    if (!openclIsScalar(type))
        openclRefuse(dec, "Local variables of type %s are not supported", typeKindSpelling(type));

    if (offset == dec->indexOffset && type == TYPE_INT)
        return openclAddVar(dec, (Var){.name = "i", .type = type, .offset = offset, .isLocal = true, .isParam = true});

    if (offset >= 0)
        openclRefuse(dec, "Internal error: unknown parameter");

    return openclAddVar(dec, (Var){.name = openclFormat(dec, "l%d", -offset), .type = type, .offset = offset, .isLocal = true});
}


static Var *openclLoadedVar(Decompiler *dec, const Value *value)
{
    if (value->kind != VAL_EXPR || value->isConst)
        return NULL;

    Var *var = openclFindVar(dec, value->text);
    return var && var->isLocal ? var : NULL;
}


static const char *openclTempVar(Decompiler *dec, TypeKind type)
{
    const char *name = openclFormat(dec, "t%d", dec->numTemps++);
    if (!openclFindVar(dec, name))
        openclAddVar(dec, (Var){.name = name, .type = type});
    return name;
}


// Block entry values are passed in variables, whose types are the widest of all incoming values
static Var *openclJoinVar(Decompiler *dec, int block, int depth, const Value *value)
{
    const char *name = openclFormat(dec, "b%d_%d", block, depth);
    const TypeKind type = value->kind == VAL_ITEM_PTR ? TYPE_INT : openclRepOf(value->type);

    Var *var = openclFindVar(dec, name);
    if (!var)
        return openclAddVar(dec, (Var){.name = name, .type = type, .typeFromConst = value->isConst});

    if (openclIsReal(var->type) != openclIsReal(type))
        openclRefuse(dec, "Unsupported control flow");

    const bool wider = (type == TYPE_REAL && var->type == TYPE_REAL32) || (type == TYPE_UINT && var->type == TYPE_INT);
    if (!value->isConst && type != var->type && (var->typeFromConst || wider))
    {
        var->type = type;
        var->typeFromConst = false;
        dec->varsChanged = true;
    }

    return var;
}


static const Var *openclRegVar(Decompiler *dec, int reg, TypeKind type)
{
    const char *name = openclFormat(dec, "r%d", reg);
    for (int suffix = 2; ; suffix++)
    {
        const Var *var = openclFindVar(dec, name);
        if (!var)
            return openclAddVar(dec, (Var){.name = name, .type = type});
        if (var->type == type)
            return var;
        name = openclFormat(dec, "r%d_%d", reg, suffix);
    }
}


static bool openclIsReservedName(const char *name)
{
    static const char *reserved[] =
    {
        "auto", "bool", "break", "case", "char", "const", "constant", "continue", "default", "do", "double", "else", "enum",
        "extern", "float", "for", "global", "goto", "half", "if", "inline", "int", "kernel", "local", "long", "private",
        "register", "restrict", "return", "short", "signed", "sizeof", "static", "struct", "switch", "typedef", "uchar",
        "uint", "ulong", "union", "unsigned", "ushort", "void", "volatile", "while", "size_t", "ptrdiff_t", "intptr_t",
        "uintptr_t", "image1d_t", "image2d_t", "image3d_t", "sampler_t", "event_t", "read_only", "write_only", "read_write",
        "get_global_id", "atomic_cmpxchg", "fabs", "sqrt", "sin", "cos", "atan", "atan2", "exp", "log", "round", "trunc",
        "ceil", "floor", "fmod", "isinf", "max", "INFINITY", "NAN", "FLT_MAX", "i", NULL
    };

    for (int i = 0; reserved[i]; i++)
        if (strcmp(reserved[i], name) == 0)
            return true;

    static const char *vectorBases[] = {"char", "uchar", "short", "ushort", "int", "uint", "long", "ulong", "float", "double", "half", "bool", NULL};
    for (int i = 0; vectorBases[i]; i++)
    {
        const size_t len = strlen(vectorBases[i]);
        if (strncmp(name, vectorBases[i], len) == 0 && isdigit((unsigned char)name[len]))
            return true;
    }

    // Names of generated variables
    return (strchr("ltbr", name[0]) && isdigit((unsigned char)name[1])) ||
           strncmp(name, "umka_", 5) == 0 || strncmp(name, "UMKA_", 5) == 0 || strncmp(name, "__", 2) == 0;
}


static const char *openclCaptureName(Decompiler *dec, const char *name)
{
    const char *base = openclIsReservedName(name) ? openclFormat(dec, "v_%s", name) : name;
    const char *cname = base;

    for (int suffix = 2; ; suffix++)
    {
        bool taken = false;
        for (int i = 0; i < dec->numCaptures && !taken; i++)
            taken = strcmp(dec->captureNames[i], cname) == 0;

        if (!taken)
            return cname;

        cname = openclFormat(dec, "%s_%d", base, suffix);
    }
}


static void openclAddAlias(Decompiler *dec, Alias alias)
{
    for (int i = 0; i < dec->numAliases; i++)
        if (dec->aliases[i].offset == alias.offset)
        {
            if (dec->aliases[i].kind != alias.kind || dec->aliases[i].capture != alias.capture)
                openclRefuse(dec, "Assigning different dynamic arrays to a variable is not supported");
            return;
        }

    dec->aliases = openclGrow(dec, dec->aliases, &dec->capacityAliases, dec->numAliases, sizeof(Alias));
    dec->aliases[dec->numAliases++] = alias;
}


static void openclBindCapture(Decompiler *dec, int localOffset, int fieldOffset, const Type *type)
{
    const Field *field = NULL;
    for (int i = 0; dec->upvaluesType && i < dec->upvaluesType->numItems && !field; i++)
        if (dec->upvaluesType->field[i]->offset == fieldOffset)
            field = dec->upvaluesType->field[i];

    if (!field)
        openclRefuse(dec, "Internal error: unknown captured variable");

    const bool isPtr = type->kind == TYPE_PTR && type->base->kind == TYPE_DYNARRAY;
    const bool isArray = type->kind == TYPE_DYNARRAY || isPtr;
    const Type *itemType = isPtr ? type->base->base : isArray ? type->base : type;

    if (!openclIsScalar(itemType->kind))
    {
        char buf[DEFAULT_STR_LEN + 1];
        openclAddAlias(dec, (Alias){.kind = ALIAS_UNSUPPORTED, .offset = localOffset, .size = type->size,
                              .spelling = openclFormat(dec, "%s of type %s", field->name, typeSpelling(&dec->umka->types, type, buf))});
        return;
    }

    int capture = 0;
    while (capture < dec->numCaptures && dec->captures[capture].offset != fieldOffset)
        capture++;

    if (capture == dec->numCaptures)
    {
        int capacity = dec->capacityCaptures;
        dec->captures = openclGrow(dec, dec->captures, &dec->capacityCaptures, dec->numCaptures, sizeof(Capture));
        dec->captureNames = openclGrow(dec, dec->captureNames, &capacity, dec->numCaptures, sizeof(const char *));

        dec->captureNames[dec->numCaptures] = openclCaptureName(dec, field->name);
        dec->captures[dec->numCaptures++] = (Capture){.offset = fieldOffset, .itemKind = itemType->kind, .itemSize = itemType->size, .isArray = isArray, .isPtr = isPtr};
    }

    const AliasKind kind = isPtr ? ALIAS_ARRAY_PTR : isArray ? ALIAS_ARRAY : ALIAS_SCALAR;
    openclAddAlias(dec, (Alias){.kind = kind, .offset = localOffset, .size = type->size, .capture = capture});
}


static int openclArrayOf(Decompiler *dec, const Value *value)
{
    if (value->kind == VAL_ARRAY)
        return value->capture;

    if (value->kind == VAL_LOCAL_PTR)
    {
        const Alias *alias = openclFindAlias(dec, value->offset, 1);
        if (alias && alias->kind == ALIAS_ARRAY)
            return alias->capture;
    }

    openclRefuse(dec, "Only captured dynamic arrays can be indexed");
    return 0;
}


static const char *openclCheckedIndex(Decompiler *dec, const Value *item)
{
    if (item->checked)
        return item->text;
    return openclFormat(dec, "UMKA_INDEX(%s, %s, %d)", item->text, dec->captureNames[item->capture], item->line);
}


static const char *openclItemRef(Decompiler *dec, const Value *item)
{
    return openclFormat(dec, "%s[%s]", dec->captureNames[item->capture], openclCheckedIndex(dec, item));
}


static void openclMaterialize(Decompiler *dec, Value *value)
{
    if (value->kind == VAL_ITEM_PTR)
    {
        const char *temp = openclTempVar(dec, TYPE_INT);
        openclEmit(dec, "%s = %s;", temp, openclCheckedIndex(dec, value));

        value->text = temp;
        value->checked = value->stable = true;
        return;
    }

    if (value->kind != VAL_EXPR || value->isConst)
        return;

    const char *temp = openclTempVar(dec, value->type);
    openclEmit(dec, "%s = %s;", temp, openclCode(dec, value, TYPE_NONE).text);

    value->text = temp;
    value->prec = PREC_PRIMARY;
    value->stable = true;
    value->hasChecks = false;
}


// Before assigning a variable, the values computed earlier are saved, as they may depend on it
static void openclProtect(Decompiler *dec)
{
    for (int i = 0; i < dec->top; i++)
        if (!dec->stack[i].stable)
            openclMaterialize(dec, &dec->stack[i]);
}


static bool openclStaticRange(const Value *value, int64_t *min, int64_t *max)
{
    if (openclIsReal(value->type))
        return false;

    if (value->isConst)
    {
        *min = *max = value->val.intVal;
        return true;
    }

    if (value->hasRange)
    {
        *min = value->min;
        *max = value->max;
        return true;
    }

    return openclIntRange(value->type, min, max);
}


static TypeKind openclRealFits(const Value *value)
{
    if (!value->isConst)
        return value->fitsType;

    const double x = openclIsReal(value->type) ? value->val.realVal : (double)value->val.intVal;
    return !(fabs(x) > FLT_MAX) ? TYPE_REAL32 : !isinf(x) ? TYPE_REAL : TYPE_NONE;
}


static Value openclCheckedInt(Decompiler *dec, Value value, TypeKind type, int64_t min, int64_t max)
{
    int64_t valueMin, valueMax;
    if (openclStaticRange(&value, &valueMin, &valueMax) && valueMin >= min && valueMax <= max)
        return value;

    const char *text = openclFormat(dec, "UMKA_RANGE(%s, %s, %s, %s, %d)", openclCode(dec, &value, TYPE_INT).text, openclIntLiteral(dec, min), openclIntLiteral(dec, max),
                              openclCheckedType(type), dec->debug[dec->ip].line);

    Value result = openclExpr(TYPE_INT, text, PREC_PRIMARY, value.stable, true);
    result.hasRange = true;
    result.min = min;
    result.max = max;
    return result;
}


static Value openclCheckedReal(Decompiler *dec, Value value, TypeKind type)
{
    const TypeKind fits = openclRealFits(&value);
    if (fits == type || fits == TYPE_REAL32)
    {
        value.fitsType = fits;
        return value;
    }

    const int line = dec->debug[dec->ip].line;
    const char *text = type == TYPE_REAL ? openclFormat(dec, "UMKA_REAL(%s, %d)", openclCode(dec, &value, TYPE_REAL).text, line)
                                         : openclFormat(dec, "UMKA_REAL32(%s, %d)", openclCode(dec, &value, TYPE_NONE).text, line);

    Value result = openclExpr(type, text, PREC_PRIMARY, value.stable, true);
    result.fitsType = type;
    return result;
}


// The VM checks that each stored value fits the type
static const char *openclStoredValue(Decompiler *dec, const Value *value, TypeKind type)
{
    if (openclIsReal(type))
    {
        const Value checked = openclCheckedReal(dec, *value, type);
        return openclCode(dec, &checked, checked.isConst ? type : TYPE_NONE).text;
    }

    int64_t min, max;
    if (!openclIntRange(type, &min, &max))
        openclRefuse(dec, "Internal error: unknown type");

    if (type == TYPE_INT || type == TYPE_UINT)
        return openclCode(dec, value, value->isConst ? openclRepOf(type) : TYPE_NONE).text;

    const Value checked = openclCheckedInt(dec, *value, type, min, max);
    return openclCode(dec, &checked, TYPE_NONE).text;
}


// Stored values have been checked, so loaded reals are in range
static Value openclLoad(TypeKind type, const char *text, bool hasChecks)
{
    Value value = openclExpr(type, text, PREC_PRIMARY, false, hasChecks);
    if (openclIsReal(type))
        value.fitsType = type;
    return value;
}


static Value openclDeref(Decompiler *dec, Value ptr, TypeKind type)
{
    switch (ptr.kind)
    {
        case VAL_LOCAL_PTR:
        {
            const Alias *alias = openclFindAlias(dec, ptr.offset, type == TYPE_STRUCT ? 1 : openclCSize(type));
            if (!alias)
            {
                if (type == TYPE_STRUCT)
                    return ptr;

                const Var *var = openclLocalVar(dec, ptr.offset, type);
                Value value = openclLoad(type, var->name, false);
                if (type == TYPE_INT && !var->mayBeNegative)
                {
                    value.hasRange = true;
                    value.min = 0;
                    value.max = INT64_MAX;
                }

                if (type == TYPE_INT && var->lenOf > 0)
                {
                    value.isLen = true;
                    value.capture = var->lenOf - 1;
                }
                return value;
            }

            if (alias->kind == ALIAS_ARRAY && type == TYPE_DYNARRAY)
                return openclArrayRef(alias->capture, false);
            if (alias->kind == ALIAS_ARRAY_PTR && type == TYPE_PTR)
                return openclArrayRef(alias->capture, true);

            if (alias->kind == ALIAS_SCALAR && type == dec->captures[alias->capture].itemKind)
                return openclLoad(type, dec->captureNames[alias->capture], false);

            break;
        }

        // Dereferencing pointers to dynamic arrays only checks them
        case VAL_ARRAY:
        {
            if (type != TYPE_DYNARRAY)
                break;

            if (ptr.mayBeNull)
            {
                openclProtect(dec);
                openclEmit(dec, "UMKA_PTR(%s, %d);", dec->captureNames[ptr.capture], dec->debug[dec->ip].line);
            }
            return openclArrayRef(ptr.capture, false);
        }

        case VAL_UNSUPPORTED:
            openclUnsupportedValue(dec, &ptr);
            break;

        case VAL_ITEM_PTR:
        {
            Capture *capture = &dec->captures[ptr.capture];
            if (type != capture->itemKind)
                break;

            capture->read = true;
            return openclLoad(type, openclItemRef(dec, &ptr), !ptr.checked);
        }

        case VAL_UPVALUES:
        {
            if (type == TYPE_STRUCT)
                return ptr;
            return (Value){.kind = VAL_CAPTURE, .type = type, .offset = ptr.offset};
        }

        default:
            break;
    }

    openclRefuse(dec, "Dereferencing %s is not supported", typeKindSpelling(type));
    return ptr;
}


static const char *openclDestination(Decompiler *dec, const Value *ptr, TypeKind type, bool read)
{
    if (ptr->kind == VAL_LOCAL_PTR)
        return openclDeref(dec, *ptr, type).text;

    if (ptr->kind == VAL_ITEM_PTR && type == dec->captures[ptr->capture].itemKind)
    {
        dec->captures[ptr->capture].read |= read;
        dec->captures[ptr->capture].written = true;
        return openclItemRef(dec, ptr);
    }

    openclRefuse(dec, "Assignment through pointers is not supported");
    return NULL;
}


static bool openclOverlapsAlias(const Decompiler *dec, int offset, int size)
{
    for (int i = 0; i < dec->numAliases; i++)
        if (offset < dec->aliases[i].offset + dec->aliases[i].size && dec->aliases[i].offset < offset + size)
            return true;
    return false;
}


// Assigned local variables are no longer known to be array indices. The value is NULL if unknown or incremented
static void openclAssigned(Decompiler *dec, int offset, int size, const Value *value, bool mayBeNegative)
{
    const int lenOf = value && value->isLen ? value->capture + 1 : -1;

    for (int i = 0; i < dec->numVars; i++)
    {
        Var *var = &dec->vars[i];
        if (!var->isLocal || var->offset < offset || var->offset >= offset + size)
            continue;

        if (mayBeNegative && !var->mayBeNegative)
        {
            var->mayBeNegative = true;
            dec->varsChanged = true;
        }

        if (var->lenOf != lenOf && var->lenOf != -1)
        {
            var->lenOf = var->lenOf == 0 ? lenOf : -1;
            dec->varsChanged = true;
        }
    }

    for (int i = 0; i < dec->numFacts; )
    {
        if (dec->facts[i].offset >= offset && dec->facts[i].offset < offset + size)
            dec->facts[i] = dec->facts[--dec->numFacts];
        else
            i++;
    }

    for (int i = 0; i < dec->top + NUM_REGS; i++)
    {
        Value *value = i < dec->top ? &dec->stack[i] : &dec->reg[i - dec->top];
        if (value->bounds && value->offset >= offset && value->offset < offset + size)
            value->bounds = false;
    }
}


static void openclZero(Decompiler *dec, Value ptr, int size)
{
    if (ptr.kind != VAL_LOCAL_PTR)
        openclRefuse(dec, "Assignment through pointers is not supported");

    if (openclOverlapsAlias(dec, ptr.offset, size))
        openclRefuse(dec, "Assigning dynamic arrays is not supported");

    openclProtect(dec);
    openclAssigned(dec, ptr.offset, size, NULL, false);

    for (int i = 0; i < dec->numVars; i++)
    {
        const Var *var = &dec->vars[i];
        if (var->isLocal && var->offset >= ptr.offset && var->offset < ptr.offset + size)
            openclEmit(dec, "%s = 0;", var->name);
    }
}


// Structures are sets of local variables
static void openclCopyStruct(Decompiler *dec, Value dest, Value src, int size)
{
    if (dest.kind != VAL_LOCAL_PTR || src.kind != VAL_LOCAL_PTR)
        openclRefuse(dec, "Assignment through pointers is not supported");

    if (openclOverlapsAlias(dec, src.offset, size) || openclOverlapsAlias(dec, dest.offset, size))
        openclRefuse(dec, "Structures with captured variables are not supported");

    openclProtect(dec);
    openclAssigned(dec, dest.offset, size, NULL, true);

    // Each field is known by a variable of the source or the destination
    for (int i = 0; i < dec->numVars; i++)
    {
        const Var var = dec->vars[i];
        if (!var.isLocal)
            continue;

        if (var.offset >= src.offset && var.offset < src.offset + size)
            openclLocalVar(dec, var.offset - src.offset + dest.offset, var.type);
        else if (var.offset >= dest.offset && var.offset < dest.offset + size)
            openclLocalVar(dec, var.offset - dest.offset + src.offset, var.type);
    }

    for (int i = 0; i < dec->numVars; i++)
    {
        const Var var = dec->vars[i];
        if (var.isLocal && var.offset >= dest.offset && var.offset < dest.offset + size)
            openclEmit(dec, "%s = %s;", var.name, openclLocalVar(dec, var.offset - dest.offset + src.offset, var.type)->name);
    }
}


static void openclStore(Decompiler *dec, Value ptr, Value value, const Type *type)
{
    // Captured variables are bound to the local variables they are copied to
    if (ptr.kind == VAL_LOCAL_PTR && (value.kind == VAL_CAPTURE || value.kind == VAL_UPVALUES))
    {
        openclBindCapture(dec, ptr.offset, value.offset, type);
        return;
    }

    if (type->kind == TYPE_STRUCT)
    {
        openclCopyStruct(dec, ptr, value, type->size);
        return;
    }

    if (type->kind == TYPE_DYNARRAY || (type->kind == TYPE_PTR && type->base->kind == TYPE_DYNARRAY))
    {
        if (ptr.kind != VAL_LOCAL_PTR)
            openclRefuse(dec, "Assigning dynamic arrays is not supported");

        const AliasKind kind = type->kind == TYPE_PTR ? ALIAS_ARRAY_PTR : ALIAS_ARRAY;
        openclAddAlias(dec, (Alias){.kind = kind, .offset = ptr.offset, .size = type->size, .capture = openclArrayOf(dec, &value)});
        return;
    }

    if (value.kind != VAL_EXPR && value.kind != VAL_LOCAL_PTR && value.kind != VAL_ITEM_PTR)
        openclUnsupportedValue(dec, &value);

    if (type->kind == TYPE_PTR)
        openclRefuse(dec, "Pointers are not supported");

    if (!openclIsScalar(type->kind) || value.kind != VAL_EXPR)
    {
        char buf[DEFAULT_STR_LEN + 1];
        openclRefuse(dec, "Assignment of type %s is not supported", typeSpelling(&dec->umka->types, type, buf));
    }

    const char *dest = openclDestination(dec, &ptr, type->kind, false);
    openclProtect(dec);

    if (ptr.kind == VAL_LOCAL_PTR)
    {
        int64_t min, max;
        openclAssigned(dec, ptr.offset, openclCSize(type->kind), &value, !openclStaticRange(&value, &min, &max) || min < 0);
    }

    openclEmit(dec, "%s = %s;", dest, openclStoredValue(dec, &value, type->kind));
}


static void openclJump(Decompiler *dec, int target)
{
    // Loops stop after run-time errors
    if (target <= dec->ip)
        openclEmit(dec, "if (umka_failed) return;");
    openclEmit(dec, "goto L%d;", target);
}


// Values on the stack are passed to a block in its entry variables, except when the block has no other predecessor
static void openclEdge(Decompiler *dec, int to, bool fallthrough)
{
    if (fallthrough && dec->numPreds[to] == 1)
    {
        dec->carriedTo = to;
        return;
    }

    BlockState *state = dec->state[to];

    if (to <= dec->ip)
    {
        if (dec->top > 0 || !state || state->depth > 0)
            openclRefuse(dec, "Unsupported control flow");
        return;
    }

    const bool created = !state;
    if (created)
    {
        state = openclAlloc(dec, sizeof(BlockState) + dec->top * sizeof(Value));
        state->depth = dec->top;
        dec->state[to] = state;
    }
    else if (state->depth != dec->top)
        openclRefuse(dec, "Unsupported control flow");

    for (int depth = 0; depth < dec->top; depth++)
    {
        const Value *value = &dec->stack[depth];
        Value *entry = &state->value[depth];

        if (!created && entry->kind != value->kind)
            openclRefuse(dec, "Unsupported control flow");

        switch (value->kind)
        {
            case VAL_EXPR:
            {
                const Var *var = openclJoinVar(dec, to, depth, value);

                // Entry values are known to be in the ranges of all incoming values
                int64_t min = 0, max = 0;
                const bool hasRange = openclStaticRange(value, &min, &max);
                const TypeKind fits = openclRealFits(value);

                if (created)
                {
                    *entry = openclExpr(var->type, var->name, PREC_PRIMARY, true, false);
                    entry->hasRange = hasRange;
                    entry->min = min;
                    entry->max = max;
                    entry->fitsType = fits;
                }
                else
                {
                    entry->hasRange &= hasRange;
                    entry->min = min < entry->min ? min : entry->min;
                    entry->max = max > entry->max ? max : entry->max;
                    entry->fitsType = fits == entry->fitsType ? fits : (fits != TYPE_NONE && entry->fitsType != TYPE_NONE) ? TYPE_REAL : TYPE_NONE;
                }

                openclEmit(dec, "%s = %s;", var->name, openclCode(dec, value, value->isConst ? openclRepOf(var->type) : TYPE_NONE).text);
                break;
            }

            case VAL_ITEM_PTR:
            {
                const Var *var = openclJoinVar(dec, to, depth, value);
                if (created)
                {
                    *entry = *value;
                    entry->text = var->name;
                    entry->checked = entry->stable = true;
                }
                else if (entry->capture != value->capture)
                    openclRefuse(dec, "Unsupported control flow");

                openclEmit(dec, "%s = %s;", var->name, openclCheckedIndex(dec, value));
                break;
            }

            default:
            {
                if (created)
                    *entry = *value;
                else if (entry->offset != value->offset || entry->capture != value->capture)
                    openclRefuse(dec, "Unsupported control flow");
                break;
            }
        }
    }
}


static void openclEnterBlock(Decompiler *dec, int ip)
{
    if (dec->isTarget[ip])
    {
        if (dec->emitting)
            openclTextAppend(dec, &dec->body, openclFormat(dec, "L%d:\n", ip));

        // Registers holding addresses are only used within a block
        for (int i = 0; i < NUM_REGS; i++)
            if (dec->reg[i].kind != VAL_EXPR)
                dec->regSet[i] = false;
    }

    if (dec->carriedTo == ip)
    {
        dec->carriedTo = -1;
        return;
    }

    dec->numFacts = 0;

    // A block not entered yet is only entered by backward jumps, with an empty stack
    BlockState *state = dec->state[ip];
    if (!state)
    {
        state = openclAlloc(dec, sizeof(BlockState));
        dec->state[ip] = state;
    }

    dec->top = state->depth;
    memcpy(dec->stack, state->value, state->depth * sizeof(Value));

    // Entry variable types may have been widened by later predecessors
    for (int i = 0; i < dec->top; i++)
        if (dec->stack[i].kind == VAL_EXPR)
            dec->stack[i].type = openclFindVar(dec, dec->stack[i].text)->type;
}


static void openclCondJump(Decompiler *dec, int target, bool ifTrue)
{
    Value cond = openclPopExpr(dec);

    const Code test = openclCode(dec, &cond, TYPE_NONE);
    openclEmit(dec, "if (%s)", ifTrue ? test.text : openclFormat(dec, "!%s", openclOperand(dec, test, PREC_UNARY)));

    // The entry values of the target are only assigned if the jump is taken
    bool block = target <= dec->ip;
    for (int i = 0; i < dec->top; i++)
        block |= dec->stack[i].kind == VAL_EXPR || dec->stack[i].kind == VAL_ITEM_PTR;

    if (block)
        openclEmit(dec, "{");

    dec->indent++;
    openclEdge(dec, target, false);
    openclJump(dec, target);
    dec->indent--;

    if (block)
        openclEmit(dec, "}");

    openclEdge(dec, dec->ip + 1, true);

    // The block that is only entered if the comparison is true knows that the variable is an index of the array
    if (!ifTrue && cond.bounds && dec->numFacts < MAX_FACTS)
    {
        dec->facts[dec->numFacts].offset = cond.offset;
        dec->facts[dec->numFacts++].capture = cond.capture;
    }
}


static bool openclAddOverflows(int64_t a, int64_t b, int64_t *result)
{
    if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b))
        return true;
    *result = a + b;
    return false;
}


static bool openclSubOverflows(int64_t a, int64_t b, int64_t *result)
{
    if ((b < 0 && a > INT64_MAX + b) || (b > 0 && a < INT64_MIN + b))
        return true;
    *result = a - b;
    return false;
}


static bool openclMulOverflows(int64_t a, int64_t b, int64_t *result)
{
    if (a > 0 ? (b > 0 ? a > INT64_MAX / b : b < INT64_MIN / a) : (b > 0 ? a < INT64_MIN / b : a != 0 && b < INT64_MAX / a))
        return true;
    *result = a * b;
    return false;
}


// Range of an integer operation, if it does not overflow
static bool openclBinaryRange(TokenKind op, const Value *lhs, const Value *rhs, int64_t *min, int64_t *max)
{
    int64_t a0, a1, b0, b1;
    if (!openclStaticRange(lhs, &a0, &a1) || !openclStaticRange(rhs, &b0, &b1))
        return false;

    switch (op)
    {
        case TOK_PLUS:  return !openclAddOverflows(a0, b0, min) && !openclAddOverflows(a1, b1, max);
        case TOK_MINUS: return !openclSubOverflows(a0, b1, min) && !openclSubOverflows(a1, b0, max);

        case TOK_MUL:
        {
            int64_t p[4];
            if (openclMulOverflows(a0, b0, &p[0]) || openclMulOverflows(a0, b1, &p[1]) ||
                openclMulOverflows(a1, b0, &p[2]) || openclMulOverflows(a1, b1, &p[3]))
                return false;

            *min = *max = p[0];
            for (int i = 1; i < 4; i++)
            {
                *min = p[i] < *min ? p[i] : *min;
                *max = p[i] > *max ? p[i] : *max;
            }
            return true;
        }

        case TOK_DIV:
        {
            if (b0 != b1 || b0 <= 0)
                return false;
            *min = a0 / b0;
            *max = a1 / b0;
            return true;
        }

        case TOK_MOD:
        {
            if (b0 != b1 || b0 <= 0)
                return false;
            *min = a0 >= 0 ? 0 : -(b0 - 1);
            *max = a1 <= 0 ? 0 : b0 - 1;
            return true;
        }

        case TOK_SHL:
        {
            if (a0 < 0 || b0 < 0 || b1 > 62 || a1 > (INT64_MAX >> b1))
                return false;
            *min = a0 << b0;
            *max = a1 << b1;
            return true;
        }

        case TOK_SHR:
        {
            if (a0 < 0 || b0 < 0 || b1 > 63)
                return false;
            *min = a0 >> b1;
            *max = a1 >> b0;
            return true;
        }

        case TOK_AND:
        {
            if (a0 < 0 && b0 < 0)
                return false;
            *min = 0;
            *max = (a0 >= 0 && b0 >= 0) ? (a1 < b1 ? a1 : b1) : a0 >= 0 ? a1 : b1;
            return true;
        }

        case TOK_OR:
        case TOK_XOR:
        {
            if (a0 < 0 || b0 < 0)
                return false;
            *min = *max = 0;
            while (*max < a1 || *max < b1)
                *max = *max << 1 | 1;
            return true;
        }

        default:
            return false;
    }
}


static void openclBinary(Decompiler *dec, TokenKind op, const Type *type)
{
    Value rhs = openclPopExpr(dec), lhs = openclPopExpr(dec);

    const TypeKind rep = openclRepOf(type->kind);
    const bool real = openclIsReal(rep);
    const int line = dec->debug[dec->ip].line;

    const char *spelling = NULL;
    int prec = 0;

    switch (op)
    {
        case TOK_PLUS:      spelling = "+";  prec = PREC_ADD;    break;
        case TOK_MINUS:     spelling = "-";  prec = PREC_ADD;    break;
        case TOK_MUL:       spelling = "*";  prec = PREC_MUL;    break;
        case TOK_DIV:       spelling = "/";  prec = PREC_MUL;    break;
        case TOK_MOD:       spelling = "%";  prec = PREC_MUL;    break;
        case TOK_SHL:       spelling = "<<"; prec = PREC_SHIFT;  break;
        case TOK_SHR:       spelling = ">>"; prec = PREC_SHIFT;  break;
        case TOK_AND:       spelling = "&";  prec = PREC_BITAND; break;
        case TOK_OR:        spelling = "|";  prec = PREC_BITOR;  break;
        case TOK_XOR:       spelling = "^";  prec = PREC_BITXOR; break;
        case TOK_EQEQ:      spelling = "=="; prec = PREC_EQ;     break;
        case TOK_NOTEQ:     spelling = "!="; prec = PREC_EQ;     break;
        case TOK_LESS:      spelling = "<";  prec = PREC_REL;    break;
        case TOK_LESSEQ:    spelling = "<="; prec = PREC_REL;    break;
        case TOK_GREATER:   spelling = ">";  prec = PREC_REL;    break;
        case TOK_GREATEREQ: spelling = ">="; prec = PREC_REL;    break;
        default:            break;
    }

    const bool bitwise = prec == PREC_SHIFT || prec == PREC_BITAND || prec == PREC_BITOR || prec == PREC_BITXOR;
    const bool comparison = prec == PREC_EQ || prec == PREC_REL;

    if (!openclIsScalar(type->kind) || !spelling || (real && bitwise))
        openclRefuse(dec, "Operator %s for type %s is not supported", lexSpelling(op), typeKindSpelling(type->kind));

    const bool stable = lhs.stable && rhs.stable;
    const bool hasChecks = lhs.hasChecks || rhs.hasChecks;
    const TypeKind resultType = comparison ? TYPE_BOOL : rep;

    // Division by zero and integer overflow are run-time errors, as on the VM
    if (op == TOK_DIV || op == TOK_MOD)
    {
        const bool safeDivisor = rhs.isConst && (real ? rhs.val.realVal != 0 : (rhs.val.intVal != 0 && (rep == TYPE_UINT || rhs.val.intVal != -1)));
        const char *a = openclCode(dec, &lhs, rep).text, *b = openclCode(dec, &rhs, rep).text;

        if (!safeDivisor)
        {
            const char *prefix = rep == TYPE_REAL32 ? "F" : rep == TYPE_REAL ? "R" : rep == TYPE_UINT ? "U" : "";
            const char *text = openclFormat(dec, "UMKA_%s%s(%s, %s, %d)", prefix, op == TOK_DIV ? "DIV" : "MOD", a, b, line);
            openclPush(dec, openclExpr(resultType, text, PREC_PRIMARY, stable, true));
            return;
        }

        if (real && op == TOK_MOD)
        {
            openclPush(dec, openclExpr(resultType, openclFormat(dec, "fmod(%s, %s)", a, b), PREC_PRIMARY, stable, hasChecks));
            return;
        }
    }

    int64_t min = 0, max = 0;
    const bool hasRange = rep == TYPE_INT && !comparison && openclBinaryRange(op, &lhs, &rhs, &min, &max);

    // Signed overflow is undefined in OpenCL C, but wraps on the VM
    if (rep == TYPE_INT && !hasRange && (op == TOK_PLUS || op == TOK_MINUS || op == TOK_MUL || op == TOK_SHL))
    {
        const char *name = op == TOK_PLUS ? "ADD" : op == TOK_MINUS ? "SUB" : op == TOK_MUL ? "MUL" : "SHL";
        const char *text = openclFormat(dec, "UMKA_%s(%s, %s)", name, openclCode(dec, &lhs, TYPE_NONE).text, openclCode(dec, &rhs, TYPE_NONE).text);
        openclPush(dec, openclExpr(rep, text, PREC_PRIMARY, stable, hasChecks));
        return;
    }

    // Shifts are not subject to the usual arithmetic conversions. Parenthesized bitwise operands avoid compiler warnings
    const Code lhsCode = (op == TOK_SHL || op == TOK_SHR) ? openclCode(dec, &lhs, rep) : openclBinaryOperand(dec, &lhs, &rhs, rep, comparison);
    const char *a = openclOperand(dec, lhsCode, bitwise ? PREC_UNARY : prec);
    const char *b = openclOperand(dec, openclBinaryOperand(dec, &rhs, &lhs, rep, comparison), bitwise ? PREC_UNARY : prec + 1);

    Value result = openclExpr(resultType, openclFormat(dec, "%s %s %s", a, spelling, b), prec, stable, hasChecks);
    result.hasRange = hasRange;
    result.min = min;
    result.max = max;

    // Non-negative variables less than the lengths of arrays are their indices
    if (rep == TYPE_INT && (op == TOK_LESS || op == TOK_GREATER))
    {
        const Value *index = op == TOK_LESS ? &lhs : &rhs, *len = op == TOK_LESS ? &rhs : &lhs;
        const Var *var = openclLoadedVar(dec, index);
        int64_t indexMin, indexMax;

        if (var && len->isLen && openclStaticRange(index, &indexMin, &indexMax) && indexMin >= 0)
        {
            result.bounds = true;
            result.offset = var->offset;
            result.capture = len->capture;
        }
    }

    openclPush(dec, result);
}


static void openclUnary(Decompiler *dec, TokenKind op, const Type *type)
{
    const TypeKind kind = type->kind;

    if (op == TOK_PLUSPLUS || op == TOK_MINUSMINUS)
    {
        Value ptr = openclPop(dec);
        if (!openclIsScalar(kind) || openclIsReal(kind))
            openclRefuse(dec, "Operator %s for type %s is not supported", lexSpelling(op), typeKindSpelling(kind));

        // Signed overflow is undefined in OpenCL C, but wraps on the VM. Array indices cannot overflow
        bool wraps = kind == TYPE_INT || kind == TYPE_INT32;
        if (wraps && ptr.kind == VAL_ITEM_PTR)
            openclMaterialize(dec, &ptr);

        const char *dest = openclDestination(dec, &ptr, kind, true);
        openclProtect(dec);

        if (ptr.kind == VAL_LOCAL_PTR)
        {
            for (int i = 0; i < dec->numFacts && op == TOK_PLUSPLUS; i++)
                wraps &= dec->facts[i].offset != ptr.offset;

            // Incremented non-negative variables would take 2^63 steps to overflow
            openclAssigned(dec, ptr.offset, openclCSize(kind), NULL, op == TOK_MINUSMINUS);
        }

        if (wraps)
            openclEmit(dec, "%s = UMKA_%s(%s, 1);", dest, op == TOK_PLUSPLUS ? "ADD" : "SUB", dest);
        else
            openclEmit(dec, "%s%s;", dest, op == TOK_PLUSPLUS ? "++" : "--");
        return;
    }

    Value value = openclPopExpr(dec);
    const bool supported = openclIsScalar(kind) && (op == TOK_PLUS || op == TOK_MINUS || (!openclIsReal(kind) && (op == TOK_XOR || (op == TOK_NOT && kind != TYPE_UINT))));
    if (!supported)
        openclRefuse(dec, "Operator %s for type %s is not supported", lexSpelling(op), typeKindSpelling(kind));

    if (op == TOK_PLUS)
    {
        openclPush(dec, value);
        return;
    }

    const TypeKind rep = openclRepOf(kind);

    int64_t min, max;
    if (op == TOK_MINUS && rep == TYPE_INT && (!openclStaticRange(&value, &min, &max) || min == INT64_MIN))
    {
        openclPush(dec, openclExpr(rep, openclFormat(dec, "UMKA_NEG(%s)", openclCode(dec, &value, TYPE_NONE).text), PREC_PRIMARY, value.stable, value.hasChecks));
        return;
    }

    const char *spelling = op == TOK_MINUS ? "-" : op == TOK_XOR ? "~" : "!";
    const char *text = openclFormat(dec, "%s%s", spelling, openclOperand(dec, openclCode(dec, &value, op == TOK_NOT ? TYPE_NONE : rep), PREC_UNARY));

    Value result = openclExpr(op == TOK_NOT ? TYPE_BOOL : rep, text, PREC_UNARY, value.stable, value.hasChecks);
    if (op == TOK_MINUS && rep == TYPE_INT)
    {
        result.hasRange = true;
        result.min = -max;
        result.max = -min;
    }
    openclPush(dec, result);
}


static void openclAssertRange(Decompiler *dec, TypeKind dest, const Type *srcType)
{
    Value value = openclPopExpr(dec);
    const TypeKind src = srcType->kind;

    if (openclIsReal(dest))
    {
        if (!openclIsReal(value.type))
            openclRefuse(dec, "Internal error: real conversion of an integer");
        openclPush(dec, openclCheckedReal(dec, value, dest));
        return;
    }

    int64_t min, max;
    if (openclIsReal(value.type) || !openclIntRange(dest, &min, &max))
        openclRefuse(dec, "Conversion to %s is not supported", typeKindSpelling(dest));

    if ((dest == TYPE_UINT && typeKindSigned(src)) || (src == TYPE_UINT && min < 0))
        min = 0;

    openclPush(dec, openclCheckedInt(dec, value, dest, min, max));
}


static void openclCallBuiltin(Decompiler *dec, TypeKind typeKind, BuiltinFunc builtin)
{
    const int line = dec->debug[dec->ip].line;

    switch (builtin)
    {
        case BUILTIN_MAKEREAL:
        case BUILTIN_MAKEREALLEFT:
        {
            const int depth = builtin == BUILTIN_MAKEREALLEFT ? 2 : 1;
            if (dec->top < depth)
                openclRefuse(dec, "Internal error: stack underflow");

            Value *value = &dec->stack[dec->top - depth];
            if (value->kind != VAL_EXPR)
                openclUnsupportedValue(dec, value);

            if (value->isConst)
                *value = openclConstant(TYPE_REAL, (Const){.realVal = typeKind == TYPE_UINT ? (double)value->val.uintVal : (double)value->val.intVal});
            else
            {
                const Code arg = openclCode(dec, value, typeKind == TYPE_UINT ? TYPE_UINT : TYPE_NONE);
                *value = openclExpr(TYPE_REAL, openclFormat(dec, "(umka_real)%s", openclOperand(dec, arg, PREC_UNARY)), PREC_UNARY, value->stable, value->hasChecks);
            }
            return;
        }

        case BUILTIN_ROUND:
        case BUILTIN_TRUNC:
        case BUILTIN_CEIL:
        case BUILTIN_FLOOR:
        {
            Value x = openclPopExpr(dec);
            const char *text = openclFormat(dec, "UMKA_TO_INT(%s(%s), %d)", vmBuiltinSpelling(builtin), openclCode(dec, &x, TYPE_REAL).text, line);
            openclPush(dec, openclExpr(TYPE_INT, text, PREC_PRIMARY, x.stable, true));
            return;
        }

        case BUILTIN_FABS:
        case BUILTIN_SIN:
        case BUILTIN_COS:
        case BUILTIN_ATAN:
        case BUILTIN_EXP:
        {
            Value x = openclPopExpr(dec);
            openclPush(dec, openclExpr(TYPE_REAL, openclFormat(dec, "%s(%s)", vmBuiltinSpelling(builtin), openclCode(dec, &x, TYPE_REAL).text), PREC_PRIMARY, x.stable, x.hasChecks));
            return;
        }

        case BUILTIN_SQRT:
        case BUILTIN_LOG:
        {
            Value x = openclPopExpr(dec);
            const char *fn = builtin == BUILTIN_SQRT ? "UMKA_SQRT" : "UMKA_LOG";
            openclPush(dec, openclExpr(TYPE_REAL, openclFormat(dec, "%s(%s, %d)", fn, openclCode(dec, &x, TYPE_REAL).text, line), PREC_PRIMARY, x.stable, true));
            return;
        }

        case BUILTIN_ATAN2:
        {
            Value x = openclPopExpr(dec), y = openclPopExpr(dec);
            const char *text = openclFormat(dec, "UMKA_ATAN2(%s, %s, %d)", openclCode(dec, &y, TYPE_REAL).text, openclCode(dec, &x, TYPE_REAL).text, line);
            openclPush(dec, openclExpr(TYPE_REAL, text, PREC_PRIMARY, x.stable && y.stable, true));
            return;
        }

        case BUILTIN_ABS:
        {
            Value x = openclPopExpr(dec);
            openclPush(dec, openclExpr(TYPE_INT, openclFormat(dec, "UMKA_ABS(%s, %d)", openclCode(dec, &x, TYPE_INT).text, line), PREC_PRIMARY, x.stable, true));
            return;
        }

        case BUILTIN_LEN:
        {
            if (typeKind != TYPE_DYNARRAY)
                openclRefuse(dec, "len() for %s is not supported", typeKindSpelling(typeKind));

            Value array = openclPop(dec);
            const int capture = openclArrayOf(dec, &array);
            const char *name = dec->captureNames[capture];

            // Only pointers can be null. Arrays with null data have length 0
            Value len = dec->captures[capture].isPtr ? openclExpr(TYPE_INT, openclFormat(dec, "UMKA_LEN(%s, %d)", name, line), PREC_PRIMARY, true, true)
                                                     : openclExpr(TYPE_INT, openclFormat(dec, "max(umka_len_%s, 0L)", name), PREC_PRIMARY, true, false);
            len.isLen = true;
            len.capture = capture;
            len.hasRange = true;
            len.min = 0;
            len.max = INT64_MAX;

            openclPush(dec, len);
            return;
        }

        default:
            openclRefuse(dec, "Built-in function %s() is not supported", vmBuiltinSpelling(builtin));
    }
}


static void openclStep(Decompiler *dec, const Instruction *instr)
{
    switch (instr->opcode)
    {
        case OP_NOP:
        case OP_ENTER_FRAME:
        case OP_LEAVE_FRAME:            break;

        case OP_PUSH:
        {
            if (instr->typeKind == TYPE_FN)
                openclPush(dec, openclUnsupported("Function values are not supported"));
            else if (instr->typeKind == TYPE_PTR)
                openclPush(dec, openclUnsupported("Pointers, strings and global variables are not supported"));
            else if (!openclIsScalar(instr->typeKind))
                openclPush(dec, openclUnsupported(openclFormat(dec, "Constants of type %s are not supported", typeKindSpelling(instr->typeKind))));
            else
                openclPush(dec, openclConstant(instr->typeKind, (Const){.intVal = instr->operand.intVal}));
            break;
        }

        case OP_PUSH_LOCAL_PTR:         openclPush(dec, openclLocalPtr(instr->operand.intVal)); break;

        case OP_PUSH_LOCAL_PTR_ZERO:
        {
            openclZero(dec, openclLocalPtr(instr->operand.int32Val[0]), instr->operand.int32Val[1]);
            openclPush(dec, openclLocalPtr(instr->operand.int32Val[0]));
            break;
        }

        case OP_PUSH_LOCAL:
        {
            if (instr->operand.intVal == dec->upvaluesOffset && instr->typeKind == TYPE_INTERFACE)
                openclPush(dec, (Value){.kind = VAL_UPVALUES_ANY, .stable = true});
            else
                openclPush(dec, openclDeref(dec, openclLocalPtr(instr->operand.intVal), instr->typeKind));
            break;
        }

        case OP_PUSH_REG:
        {
            if (!dec->regSet[instr->operand.intVal])
                openclRefuse(dec, "Function calls are not supported");
            openclPush(dec, dec->reg[instr->operand.intVal]);
            break;
        }

        case OP_POP:
        {
            for (int i = 0; i < instr->operand.intVal; i++)
            {
                Value value = openclPop(dec);
                if (value.kind == VAL_EXPR && value.hasChecks)
                    openclEmit(dec, "(void)%s;", openclOperand(dec, openclCode(dec, &value, TYPE_NONE), PREC_UNARY));
                else if (value.kind == VAL_ITEM_PTR && !value.checked)
                    openclEmit(dec, "(void)%s;", openclCheckedIndex(dec, &value));
            }
            break;
        }

        case OP_POP_REG:
        {
            const int reg = instr->operand.intVal;
            Value value = openclPop(dec);

            if (value.kind == VAL_EXPR)
            {
                openclProtect(dec);
                const Var *var = openclRegVar(dec, reg, value.isConst ? openclRepOf(value.type) : value.type);
                openclEmit(dec, "%s = %s;", var->name, openclCode(dec, &value, value.isConst ? var->type : TYPE_NONE).text);
                value = openclExpr(var->type, var->name, PREC_PRIMARY, false, false);
            }
            else if (value.kind == VAL_ITEM_PTR && !value.checked)
                openclMaterialize(dec, &value);

            dec->reg[reg] = value;
            dec->regSet[reg] = true;
            break;
        }

        case OP_POP_LOCAL:
        {
            Value value = openclPop(dec);
            openclStore(dec, openclLocalPtr(instr->operand.intVal), value, instr->type);
            break;
        }

        case OP_DUP:
        {
            if (dec->top <= 0)
                openclRefuse(dec, "Internal error: stack underflow");

            // Computations and checks are not repeated
            Value *value = &dec->stack[dec->top - 1];
            if ((value->kind == VAL_EXPR && (value->prec < PREC_PRIMARY || value->hasChecks)) || (value->kind == VAL_ITEM_PTR && !value->checked))
                openclMaterialize(dec, value);

            openclPush(dec, *value);
            break;
        }

        case OP_SWAP:
        {
            Value top = openclPop(dec), next = openclPop(dec);
            openclPush(dec, top);
            openclPush(dec, next);
            break;
        }

        case OP_ZERO:
        {
            Value ptr = openclPop(dec);
            openclZero(dec, ptr, instr->operand.intVal);
            break;
        }

        case OP_DEREF:
        {
            Value ptr = openclPop(dec);
            openclPush(dec, openclDeref(dec, ptr, instr->typeKind));
            break;
        }

        case OP_ASSIGN:
        {
            Value value = openclPop(dec), ptr = openclPop(dec);
            openclStore(dec, ptr, value, instr->type);
            break;
        }

        case OP_SWAP_ASSIGN:
        {
            Value ptr = openclPop(dec), value = openclPop(dec);
            openclStore(dec, ptr, value, instr->type);
            break;
        }

        case OP_UNARY:                  openclUnary(dec, instr->tokKind, instr->type); break;
        case OP_BINARY:                 openclBinary(dec, instr->tokKind, instr->type); break;

        case OP_GET_DYNARRAY_PTR:
        case OP_GET_DYNARRAY:
        {
            Value index = openclPopExpr(dec), array = openclPop(dec);
            if (index.hasChecks)
                openclMaterialize(dec, &index);

            Value item = {.kind = VAL_ITEM_PTR, .capture = openclArrayOf(dec, &array), .text = openclCode(dec, &index, TYPE_INT).text,
                          .stable = index.stable, .line = dec->debug[dec->ip].line};

            const Var *var = openclLoadedVar(dec, &index);
            for (int i = 0; var && i < dec->numFacts && !item.checked; i++)
                item.checked = dec->facts[i].offset == var->offset && dec->facts[i].capture == item.capture;

            openclPush(dec, instr->opcode == OP_GET_DYNARRAY ? openclDeref(dec, item, instr->typeKind) : item);
            break;
        }

        case OP_GET_FIELD_PTR:
        case OP_GET_FIELD:
        {
            Value ptr = openclPop(dec);
            if (ptr.kind != VAL_UPVALUES && ptr.kind != VAL_LOCAL_PTR)
                openclRefuse(dec, "Structures are only supported as local variables");

            ptr.offset += instr->operand.intVal;
            openclPush(dec, instr->opcode == OP_GET_FIELD ? openclDeref(dec, ptr, instr->typeKind) : ptr);
            break;
        }

        case OP_ASSERT_TYPE:
        {
            Value value = openclPop(dec);
            if (value.kind != VAL_UPVALUES_ANY || instr->type->kind != TYPE_PTR || instr->type->base->kind != TYPE_STRUCT)
                openclRefuse(dec, "Interfaces are not supported");

            dec->upvaluesType = instr->type->base;
            openclPush(dec, (Value){.kind = VAL_UPVALUES, .stable = true});
            break;
        }

        case OP_ASSERT_RANGE:           openclAssertRange(dec, instr->typeKind, instr->type); break;

        case OP_GOTO:
        {
            openclEdge(dec, instr->operand.intVal, false);
            openclJump(dec, instr->operand.intVal);
            break;
        }

        case OP_GOTO_IF:                openclCondJump(dec, instr->operand.intVal, true); break;
        case OP_GOTO_IF_NOT:            openclCondJump(dec, instr->operand.intVal, false); break;
        case OP_CALL_BUILTIN:           openclCallBuiltin(dec, instr->typeKind, instr->operand.builtinVal); break;
        case OP_RETURN:                 openclEmit(dec, "return;"); break;

        case OP_PUSH_GLOBAL:            openclRefuse(dec, "Global variables are not supported");
        case OP_PUSH_ZERO:
        case OP_PUSH_UPVALUE:
        case OP_ASSIGN_PARAM:
        case OP_CALL:
        case OP_CALL_INDIRECT:
        case OP_CALL_EXTERN:            openclRefuse(dec, "Function calls are not supported");
        case OP_GET_ARRAY_PTR:
        case OP_GET_ARRAY:              openclRefuse(dec, "Static arrays and strings are not supported");
        case OP_GET_MAP_PTR:
        case OP_GET_MAP:                openclRefuse(dec, "Maps are not supported");
        default:                        openclRefuse(dec, "Instruction %d is not supported", instr->opcode);
    }
}


static bool openclIsJump(Opcode opcode)
{
    return opcode == OP_GOTO || opcode == OP_GOTO_IF || opcode == OP_GOTO_IF_NOT;
}


static bool openclEndsBlock(Opcode opcode)
{
    return openclIsJump(opcode) || opcode == OP_RETURN || opcode == OP_HALT;
}


static void openclAnalyze(Decompiler *dec, int codeSize)
{
    dec->reachable = calloc(codeSize + 1, sizeof(bool));
    dec->isTarget  = calloc(codeSize + 1, sizeof(bool));
    dec->isLeader  = calloc(codeSize + 1, sizeof(bool));
    dec->numPreds  = calloc(codeSize + 1, sizeof(int));
    dec->state     = calloc(codeSize + 1, sizeof(BlockState *));

    int *work = calloc(2 * codeSize + 2, sizeof(int));
    int numWork = 0;

    if (!work || !dec->reachable || !dec->isTarget || !dec->isLeader || !dec->numPreds || !dec->state)
    {
        free(work);
        openclRefuse(dec, "Out of memory");
    }

    work[numWork++] = dec->entry;
    dec->end = dec->entry;

    while (numWork > 0)
    {
        const int ip = work[--numWork];
        if (dec->reachable[ip])
            continue;

        dec->reachable[ip] = true;
        if (ip + 1 > dec->end)
            dec->end = ip + 1;

        const Instruction *instr = &dec->code[ip];

        int succ[2], numSucc = 0;
        if (openclIsJump(instr->opcode))
        {
            succ[numSucc++] = instr->operand.intVal;
            if (instr->operand.intVal >= 0 && instr->operand.intVal < codeSize)
                dec->isTarget[instr->operand.intVal] = dec->isLeader[instr->operand.intVal] = true;
        }

        if (openclEndsBlock(instr->opcode))
            dec->isLeader[ip + 1] = true;

        if (instr->opcode != OP_GOTO && instr->opcode != OP_RETURN && instr->opcode != OP_HALT)
            succ[numSucc++] = ip + 1;

        for (int i = 0; i < numSucc; i++)
        {
            if (succ[i] < 0 || succ[i] >= codeSize)
            {
                free(work);
                dec->ip = ip;
                openclRefuse(dec, "Internal error: jump out of the code");
            }
            dec->numPreds[succ[i]]++;
            work[numWork++] = succ[i];
        }
    }

    free(work);
}


static void openclPass(Decompiler *dec, bool emitting)
{
    dec->emitting = emitting;
    dec->varsChanged = false;
    dec->top = 0;
    dec->carriedTo = -1;
    dec->numFacts = 0;
    dec->numTemps = 0;
    dec->numAliases = 0;
    dec->upvaluesType = NULL;
    dec->indent = 1;
    dec->body.len = 0;
    memset(dec->regSet, 0, sizeof(dec->regSet));
    memset(dec->state, 0, (dec->end + 1) * sizeof(BlockState *));

    for (int ip = dec->entry; ip < dec->end; ip++)
    {
        if (!dec->reachable[ip])
            continue;

        dec->ip = ip;
        if (ip != dec->entry && dec->isLeader[ip])
            openclEnterBlock(dec, ip);

        const Instruction *instr = &dec->code[ip];
        openclStep(dec, instr);

        if (!openclEndsBlock(instr->opcode) && dec->isLeader[ip + 1])
            openclEdge(dec, ip + 1, true);
    }
}


static const char *openclAssemble(Decompiler *dec, const KernelInfo *info)
{
    Text src = {0};

    // The global range is rounded up to a multiple of the work-group size, so the actual work-item count is passed
    openclTextAppend(dec, &src, openclFormat(dec, "kernel void %s(long umka_count", info->name));

    for (int i = 0; i < dec->numCaptures; i++)
    {
        const char *type = openclCType(dec->captures[i].itemKind), *name = dec->captureNames[i];
        if (dec->captures[i].isArray)
            openclTextAppend(dec, &src, openclFormat(dec, ", global %s *%s, long umka_len_%s", type, name, name));
        else
            openclTextAppend(dec, &src, openclFormat(dec, ", %s %s", type, name));
    }

    openclTextAppend(dec, &src, ", global long *umka_error)\n{\n    long i = get_global_id(0);\n    if (i >= umka_count)\n        return;\n\n    int umka_failed = 0;\n");

    for (int i = 0; i < dec->numVars; i++)
        if (!dec->vars[i].isParam)
            openclTextAppend(dec, &src, openclFormat(dec, "    %s %s = 0;\n", openclCType(dec->vars[i].type), dec->vars[i].name));

    openclTextAppend(dec, &src, "\n");
    if (dec->body.data)
        openclTextAppend(dec, &src, dec->body.data);
    openclTextAppend(dec, &src, "}\n");

    char *result = storageAdd(&dec->umka->storage, src.len + 1);
    memcpy(result, src.data, src.len + 1);
    free(src.data);
    return result;
}


static void openclTranslate(Decompiler *dec, KernelInfo *info)
{
    Umka *umka = dec->umka;
    const int codeSize = umka->gen.ip;

    if (dec->entry <= 0 || dec->entry + 1 >= codeSize || dec->code[dec->entry].opcode != OP_ENTER_FRAME)
    {
        dec->ip = 0;
        openclRefuse(dec, "Internal error: invalid entry point");
    }

    info->fileName = dec->debug[dec->entry + 1].fileName;
    info->line = dec->debug[dec->entry + 1].line;

    // Parameters: #upvalues, i
    const StackFrameLayout *layout = dec->code[dec->entry].operand.ptrVal;
    if (layout->numParams != 2 || layout->numResultParams != 0 || layout->resultType->kind != TYPE_VOID ||
        layout->param[0].type->kind != TYPE_INTERFACE || layout->param[1].type->kind != TYPE_INT)
        openclRefuse(dec, "Internal error: kernel is not of type fn (i: int)");

    dec->upvaluesOffset = (layout->param[0].firstSlotIndex + 2) * sizeof(Slot);
    dec->indexOffset    = (layout->param[1].firstSlotIndex + 2) * sizeof(Slot);

    openclAnalyze(dec, codeSize);

    // Find all variables and their types, then emit the code
    int passes = 0;
    do
    {
        if (++passes > MAX_PASSES)
            openclRefuse(dec, "Internal error: variables not found");
        openclPass(dec, false);
    } while (dec->varsChanged);

    openclPass(dec, true);

    Capture *captures = storageAdd(&umka->storage, dec->numCaptures * sizeof(Capture) + 1);
    if (dec->numCaptures > 0)
        memcpy(captures, dec->captures, dec->numCaptures * sizeof(Capture));

    info->captures = captures;
    info->numCaptures = dec->numCaptures;
    info->source = openclAssemble(dec, info);
}


KernelInfo *openclDecompile(Umka *umka, int64_t entryOffset)
{
    KernelInfo *info = storageAdd(&umka->storage, sizeof(KernelInfo));
    info->entryOffset = entryOffset;
    snprintf(info->name, sizeof(info->name), "umka_kernel_%lld", (long long)entryOffset);

    Decompiler *dec = calloc(1, sizeof(Decompiler));
    if (!dec)
    {
        info->error = "Out of memory";
        return info;
    }

    dec->umka = umka;
    dec->code = umka->gen.code;
    dec->debug = umka->gen.debugPerInstr;
    dec->entry = dec->ip = entryOffset;

    if (setjmp(dec->jmp) == 0)
        openclTranslate(dec, info);
    else
    {
        char *error = storageAdd(&umka->storage, strlen(dec->error) + 1);
        strcpy(error, dec->error);
        info->error = error;
    }

    while (dec->chunks)
    {
        Chunk *next = dec->chunks->next;
        free(dec->chunks);
        dec->chunks = next;
    }

    free(dec->reachable);
    free(dec->isTarget);
    free(dec->isLeader);
    free(dec->numPreds);
    free(dec->state);
    free(dec->vars);
    free(dec->captures);
    free(dec->captureNames);
    free(dec->aliases);
    free(dec->body.data);
    free(dec);

    return info;
}
