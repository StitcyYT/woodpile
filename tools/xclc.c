#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_VARS 256
#define MAX_FUNCS 256
#define MAX_STRINGS 256
#define MAX_INCLUDE_DEPTH 16
#define MAX_GVARS 256
#define MAX_DEFINES 256
#define MAX_SRC_SIZE 1048576
#define MAX_FIELDS 16
#define MAX_TYPES 64

// ── Error reporting ──
#define RST "\x1b[0m"
#define BLD "\x1b[1m"
#define RED "\x1b[31m"
#define YEL "\x1b[33m"
#define GRN "\x1b[32m"
#define CYN "\x1b[36m"

typedef struct {
    char* filename;
    char* src;
    int err_count;
} ErrorCtx;

static void err_print_line(ErrorCtx* ec, int line, int col) {
    if(!ec->src) return;
    int l = 1, i = 0;
    char* start = ec->src;
    while(ec->src[i]) {
        if(l == line) { start = ec->src + i; break; }
        if(ec->src[i] == '\n') l++;
        i++;
    }
    if(l != line) return;
    char* end = start;
    while(*end && *end != '\n') end++;
    int len = (int)(end - start);
    int lw = 1, ln = line;
    while(ln > 9) { lw++; ln /= 10; }
    fprintf(stderr, "%s%*s%s %s|%s\n", BLD, lw, "", RST, CYN, RST);
    fprintf(stderr, "%s%*d%s %s|%s %.*s\n", BLD, lw, line, RST, CYN, RST, len, start);
    fprintf(stderr, "%s%*s%s %s|%s ", BLD, lw, "", RST, CYN, RST);
    for(int s = 1; s < col; s++) fputc(' ', stderr);
    fprintf(stderr, "%s%s^%s\n", BLD, RED, RST);
}

static void error_at(ErrorCtx* ec, int line, int col, char* type, char* fmt, ...) {;
    (void)type; ec->err_count++;
    fprintf(stderr, "%s%serror%s: ", BLD, RED, RST);
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
    fputc('\n', stderr);
    fprintf(stderr, " %s-->%s %s:%d:%d\n", CYN, RST, ec->filename ? ec->filename : "?", line, col);
    err_print_line(ec, line, col);
}

static void error(ErrorCtx* ec, char* fmt, ...) {;
    ec->err_count++;
    fprintf(stderr, "%s%serror%s: ", BLD, RED, RST);
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
    fputc('\n', stderr);
}

typedef struct { char* name; int offset; int size; int array_count; } FieldInfo;
typedef struct { char* name; FieldInfo fields[MAX_FIELDS]; int fcount; int size; } StructType;
static StructType struct_types[MAX_TYPES];
static int stype_count;

int find_struct_type(char* name) {
    for(int i=0;i<stype_count;i++) if(!strcmp(struct_types[i].name,name)) return i;
    return -1;
}
int add_struct_type(char* name) {
    int i = find_struct_type(name);
    if(i>=0) return i;
    struct_types[stype_count].name = strdup(name);
    struct_types[stype_count].fcount = 0;
    struct_types[stype_count].size = 0;
    return stype_count++;
}

typedef enum {
    TOK_INCLUDE, TOK_FN, TOK_STATIC, TOK_INLINE,
    TOK_SYSOUT, TOK_RET, TOK_EXTERN, TOK_NONE,
    TOK_INT, TOK_FLOAT, TOK_DOUBLE, TOK_STRING, TOK_CHAR,
    TOK_UNDEFINED, TOK_SHORT, TOK_LONG, TOK_SMALL, TOK_WRITE, TOK_VAR, TOK_DEFINE, TOK_BOOL,
    TOK_IF, TOK_ELSE, TOK_WHILE, TOK_FOR, TOK_TRUE, TOK_FALSE,
    TOK_NAMESPACE, TOK_USE,
    TOK_TYPEOF, TOK_CONST,
    TOK_IDENTIFIER, TOK_STRING_LITERAL, TOK_INT_LITERAL, TOK_FLOAT_LITERAL,
    TOK_LPAREN, TOK_RPAREN, TOK_LBRACE, TOK_RBRACE,
    TOK_SEMICOLON, TOK_COLON, TOK_COMMA, TOK_DOT, TOK_STAR, TOK_EQUALS, TOK_EQEQ, TOK_BANG,
    TOK_PLUS, TOK_MINUS, TOK_LT, TOK_GT,
    TOK_PLUSEQUAL, TOK_MINUSEQUAL, TOK_PLUSPLUS, TOK_MINUSMINUS, TOK_SLASH, TOK_DIVEQUAL,
    TOK_GTE, TOK_LTE, TOK_NOTEQ,
    TOK_AND, TOK_OR,
    TOK_PIPE, TOK_BITAND, TOK_TILDE, TOK_SHR, TOK_SHL,
    TOK_LBRACKET, TOK_RBRACKET,
    TOK_SIZEOF,
    TOK_MULTEQUAL, TOK_MOD, TOK_XOR,
    TOK_BREAK, TOK_CONTINUE,
    TOK_INCDLL, TOK_DLLCALL, TOK_PUB,
    TOK_QUESTION, TOK_DOTDOTDOT, TOK_ASM, TOK_EOF, TOK_ERROR
} TokenType;

const char* tok_names[] = {
    "include","fn","static","inline",
    "SysOut","ret","extern","none",
    "int","float","double","string","char",
    "undefined","short","long","small","write","var","define","bool",
    "if","else","while","for","true","false",
    "namespace","use","typeof","const",
    "identifier","string_literal","int_literal","float_literal",
    "(",")","{","}",";",":",",",".","*","=","==","!",
    "+","-","<",">",
    "+=","-=","++","/","/=",
    ">=","<=","!=",
    "&&","||","|","&","~",">>","<<",
    "[","]",
    "lsizeof",
    "*=","%","^",
    "break","continue",
    "incdll","dllcall","pub",
    "?","...","__asm__","EOF","ERROR"
};

typedef struct { TokenType type; char* value; long long int_val; int line; int col; } Token;

// ── TokenGenerator: on-demand token producer ──

typedef struct {
    char* src; int pos; int line; int col;
    Token current; int has_current;
    ErrorCtx* ec;
} TokenGenerator;

void TokenGenerator_init(TokenGenerator* tg, char* src, ErrorCtx* ec) {
    tg->src = src; tg->pos = 0; tg->line = 1; tg->col = 1; tg->has_current = 0; tg->ec = ec;
}

int is_id_start(char c) { return isalpha(c) || c == '_'; }
int is_id_cont(char c) { return isalnum(c) || c == '_'; }
char* sdup(const char* s) { char* d = malloc(strlen(s)+1); strcpy(d,s); return d; }

TokenType lookup_kw(char* w) {
    if(!strcmp(w,"define"))return TOK_DEFINE;
    if(!strcmp(w,"char"))return TOK_CHAR;
    if(!strcmp(w,"double"))return TOK_DOUBLE;
    if(!strcmp(w,"float"))return TOK_FLOAT;
    if(!strcmp(w,"fn"))return TOK_FN;
    if(!strcmp(w,"include"))return TOK_INCLUDE;
    if(!strcmp(w,"if"))return TOK_IF;
    if(!strcmp(w,"else"))return TOK_ELSE;
    if(!strcmp(w,"for"))return TOK_FOR;
    if(!strcmp(w,"while"))return TOK_WHILE;
    if(!strcmp(w,"int"))return TOK_INT;
    if(!strcmp(w,"long"))return TOK_LONG;
    if(!strcmp(w,"none"))return TOK_NONE;
    if(!strcmp(w,"ret"))return TOK_RET;
    if(!strcmp(w,"short"))return TOK_SHORT;
    if(!strcmp(w,"small"))return TOK_SMALL;
    if(!strcmp(w,"static"))return TOK_STATIC;
    if(!strcmp(w,"inline"))return TOK_INLINE;
    if(!strcmp(w,"SysOut"))return TOK_SYSOUT;
    if(!strcmp(w,"const"))return TOK_CONST;
    if(!strcmp(w,"typeof"))return TOK_TYPEOF;
    if(!strcmp(w,"bool"))return TOK_BOOL;
    if(!strcmp(w,"void"))return TOK_NONE;
    if(!strcmp(w,"true"))return TOK_TRUE;
    if(!strcmp(w,"false"))return TOK_FALSE;
    if(!strcmp(w,"namespace"))return TOK_NAMESPACE;
    if(!strcmp(w,"use"))return TOK_USE;
    if(!strcmp(w,"break"))return TOK_BREAK;
    if(!strcmp(w,"continue"))return TOK_CONTINUE;
    if(!strcmp(w,"var"))return TOK_VAR;
    if(!strcmp(w,"undefined"))return TOK_UNDEFINED;
    if(!strcmp(w,"incdll"))return TOK_INCDLL;
    if(!strcmp(w,"dllcall"))return TOK_DLLCALL;
    if(!strcmp(w,"pub"))return TOK_PUB;
    if(!strcmp(w,"__asm__"))return TOK_ASM;

    if(!strcmp(w,"lsizeof"))return TOK_SIZEOF;
    if(w[0]=='E'&&w[1]&&(w[1]=='0'||(w[1]>='0'&&w[1]<='9'))) return TOK_INT_LITERAL;
    return TOK_IDENTIFIER;
}

static Token make_tok(TokenType t, char* v, long long n, int line, int col) {
    Token tok; tok.type = t; tok.value = v; tok.int_val = n; tok.line = line; tok.col = col; return tok;
}

Token TokenGenerator_next(TokenGenerator* tg) {
    if(tg->has_current) { tg->has_current = 0; return tg->current; }
    while(tg->src[tg->pos]) {
        char c = tg->src[tg->pos];
        if(c==' '||c=='\t'||c=='\r') { tg->pos++; tg->col++; continue; }
        if(c=='\n') { tg->line++; tg->pos++; tg->col = 1; continue; }
        int start_col = tg->col;
        if(c=='/'&&tg->src[tg->pos+1]=='/'&&tg->src[tg->pos+2]=='/') {
            while(tg->src[tg->pos]&&tg->src[tg->pos]!='\n') { tg->pos++; tg->col++; }
            continue;
        }
        if(c=='"') {
            tg->pos++; tg->col++; int len=0,cap=64; char* str=malloc(cap);
            while(tg->src[tg->pos]&&tg->src[tg->pos]!='"') {
                if(tg->src[tg->pos]=='\n') { tg->line++; tg->col = 1; }
                if(tg->src[tg->pos]=='\\') {
                    tg->pos++; tg->col++;
                    switch(tg->src[tg->pos]) {
                        case'n':str[len++]='\n';break; case't':str[len++]='\t';break;
                        case'r':str[len++]='\r';break; case'0':str[len++]='\0';break;
                        case'\\':str[len++]='\\';break; case'"':str[len++]='"';break;
                        default:str[len++]=tg->src[tg->pos];
                    }
                } else str[len++]=tg->src[tg->pos];
                if(len>=cap-1){cap*=2;str=realloc(str,cap);}
                tg->pos++; tg->col++;
            }
            str[len]=0; if(tg->src[tg->pos]=='"') { tg->pos++; tg->col++; }
            return make_tok(TOK_STRING_LITERAL,str,0,tg->line,start_col);
        }
        if(is_id_start(c)) {
            int s=tg->pos; while(is_id_cont(tg->src[tg->pos])) { tg->pos++; tg->col++; }
            char* w=malloc(tg->pos-s+1); strncpy(w,tg->src+s,tg->pos-s); w[tg->pos-s]=0;
            TokenType kw = lookup_kw(w);
            if(kw == TOK_INT_LITERAL) return make_tok(TOK_INT_LITERAL,w,atoll(w+1),tg->line,start_col);
            return make_tok(kw,w,0,tg->line,start_col);
        }
        if(c=='!') {
            if(tg->src[tg->pos+1]=='=') { tg->pos+=2; tg->col+=2; return make_tok(TOK_NOTEQ,NULL,0,tg->line,start_col); }
            tg->pos++; tg->col++; int s=tg->pos;
            while(is_id_cont(tg->src[tg->pos])) { tg->pos++; tg->col++; }
            if(tg->pos==s) return make_tok(TOK_BANG,NULL,0,tg->line,start_col);
            char* w=malloc(tg->pos-s+2); w[0]='!';
            strncpy(w+1,tg->src+s,tg->pos-s); w[tg->pos-s+1]=0;
            TokenType kw=lookup_kw(w);
            if(kw==TOK_INT_LITERAL) { return make_tok(TOK_INT_LITERAL,w,atoll(w+1),tg->line,start_col); }
            free(w); tg->pos=s; tg->col = start_col + 1;
            return make_tok(TOK_BANG,NULL,0,tg->line,start_col);
        }
        if(isdigit(c)||(c=='0'&&(tg->src[tg->pos+1]=='x'||tg->src[tg->pos+1]=='X'))) {
            int s=tg->pos;
            if(tg->src[tg->pos]=='0'&&(tg->src[tg->pos+1]=='x'||tg->src[tg->pos+1]=='X')) {
                tg->pos+=2; tg->col+=2; while(isxdigit(tg->src[tg->pos])) { tg->pos++; tg->col++; }
            } else {
                while(isdigit(tg->src[tg->pos])) { tg->pos++; tg->col++; }
                if(tg->src[tg->pos]=='.'||tg->src[tg->pos]=='e'||tg->src[tg->pos]=='E') {
                    if(tg->src[tg->pos]=='.') { tg->pos++; tg->col++; while(isdigit(tg->src[tg->pos])) { tg->pos++; tg->col++; } }
                    if(tg->src[tg->pos]=='e'||tg->src[tg->pos]=='E') {
                        tg->pos++; tg->col++;
                        if(tg->src[tg->pos]=='+'||tg->src[tg->pos]=='-') { tg->pos++; tg->col++; }
                        while(isdigit(tg->src[tg->pos])) { tg->pos++; tg->col++; }
                    }
                    char* str=malloc(tg->pos-s+1); strncpy(str,tg->src+s,tg->pos-s); str[tg->pos-s]=0;
                    double d = strtod(str,NULL); long long bits;
                    memcpy(&bits, &d, 8);
                    return make_tok(TOK_FLOAT_LITERAL,str,bits,tg->line,start_col);
                }
            }
            char* n=malloc(tg->pos-s+1); strncpy(n,tg->src+s,tg->pos-s); n[tg->pos-s]=0;
            return make_tok(TOK_INT_LITERAL,n,strtoll(n,NULL,0),tg->line,start_col);
        }
        if(c=='\'') {
            tg->pos++; tg->col++; long long ch;
            if(tg->src[tg->pos]=='\\') {
                tg->pos++; tg->col++;
                switch(tg->src[tg->pos]) {
                    case'n':ch='\n';break; case't':ch='\t';break;
                    case'r':ch='\r';break; case'0':ch='\0';break;
                    case'\\':ch='\\';break; case'\'':ch='\'';break;
                    default:ch=tg->src[tg->pos];
                }
                tg->pos++; tg->col++;
            } else { ch=tg->src[tg->pos]; tg->pos++; tg->col++; }
            if(tg->src[tg->pos]=='\''){tg->pos++;tg->col++;}
            return make_tok(TOK_INT_LITERAL,NULL,ch,tg->line,start_col);
        }
        // Single-char tokens
        Token result; result.value=NULL; result.int_val=0; result.line=tg->line; result.col=start_col; tg->pos++; tg->col++;
        switch(c) {
            case'(':result.type=TOK_LPAREN;break; case')':result.type=TOK_RPAREN;break;
            case'{':result.type=TOK_LBRACE;break; case'}':result.type=TOK_RBRACE;break;
            case';':result.type=TOK_SEMICOLON;break; case':':result.type=TOK_COLON;break;
            case',':result.type=TOK_COMMA;break;
            case'.':result.type=tg->src[tg->pos]=='.'&&tg->src[tg->pos+1]=='.'?(tg->pos+=2,tg->col+=2,TOK_DOTDOTDOT):TOK_DOT;break;
            case'*':result.type=tg->src[tg->pos]=='='?(tg->pos++,tg->col++,TOK_MULTEQUAL):TOK_STAR;break;
            case'+':result.type=tg->src[tg->pos]=='+'?(tg->pos++,tg->col++,TOK_PLUSPLUS):tg->src[tg->pos]=='='?(tg->pos++,tg->col++,TOK_PLUSEQUAL):TOK_PLUS;break;
            case'-':result.type=tg->src[tg->pos]=='-'?(tg->pos++,tg->col++,TOK_MINUSMINUS):tg->src[tg->pos]=='='?(tg->pos++,tg->col++,TOK_MINUSEQUAL):TOK_MINUS;break;
            case'/':result.type=(tg->src[tg->pos]=='='?(tg->pos++,tg->col++,TOK_DIVEQUAL):TOK_SLASH);break;
            case'<':result.type=(tg->src[tg->pos]=='<'?(tg->pos++,tg->col++,TOK_SHL):tg->src[tg->pos]=='='?(tg->pos++,tg->col++,TOK_LTE):TOK_LT);break;
            case'>':result.type=(tg->src[tg->pos]=='>'?(tg->pos++,tg->col++,TOK_SHR):tg->src[tg->pos]=='='?(tg->pos++,tg->col++,TOK_GTE):TOK_GT);break;
            case'=':result.type=(tg->src[tg->pos]=='='?(tg->pos++,tg->col++,TOK_EQEQ):TOK_EQUALS);break;
            case'&':result.type=(tg->src[tg->pos]=='&'?(tg->pos++,tg->col++,TOK_AND):TOK_BITAND);break;
            case'~':result.type=TOK_TILDE;break;
            case'|':result.type=(tg->src[tg->pos]=='|'?(tg->pos++,tg->col++,TOK_OR):TOK_PIPE);break;
            case'%':result.type=TOK_MOD;break;
            case'^':result.type=TOK_XOR;break;
            case'?':result.type=TOK_QUESTION;break;
            case'[':result.type=TOK_LBRACKET;break; case']':result.type=TOK_RBRACKET;break;
            default:
                error_at(tg->ec, tg->line, start_col, "lexer", "unexpected '%c'", c);;
                result.type=TOK_ERROR;
        }
        return result;
    }
    return make_tok(TOK_EOF,NULL,0,tg->line,tg->col);
}

Token TokenGenerator_peek(TokenGenerator* tg) {
    if(!tg->has_current) { tg->current = TokenGenerator_next(tg); tg->has_current = 1; }
    return tg->current;
}

Token TokenGenerator_expect(TokenGenerator* tg, TokenType ty) {
    Token t = TokenGenerator_next(tg);
    if(t.type!=ty) {
        error_at(tg->ec, t.line, t.col, "expected", "expected %s, got %s%s%s", tok_names[ty], tok_names[t.type], t.value ? " (" : "", t.value ? t.value : "");;
        if(t.value) free(t.value);
    }
    return t;
}

// ── AST ──

typedef enum {
    NODE_PROGRAM, NODE_INCLUDE, NODE_FN_DEF, NODE_XFN_DEF,
    NODE_EXTERN_FN_DECL,
    NODE_PARAM, NODE_BLOCK, NODE_VAR_DECL, NODE_RETURN,
    NODE_SYSOUT_CALL, NODE_EXTERN_CALL,
    NODE_FUNC_CALL, NODE_MODULE_CALL, NODE_STRING_LITERAL, NODE_FLOAT_LITERAL,
    NODE_INT_LITERAL, NODE_IDENTIFIER, NODE_DOT_ACCESS, NODE_WRITE_CALL,
    NODE_DEFINE,     NODE_IF, NODE_ASSIGN, NODE_ELSE, NODE_EQEQ, NODE_WHILE, NODE_FOR,
    NODE_TYPEOF_DEF,
    NODE_ARRAY_ACCESS,
    NODE_ADD, NODE_SUB, NODE_DIV, NODE_LT, NODE_GT, NODE_NE, NODE_GE, NODE_LE,
    NODE_AND, NODE_OR,
    NODE_BITOR, NODE_BITAND, NODE_XOR, NODE_SHR, NODE_SHL,
    NODE_BITNOT,
    NODE_MUL, NODE_MOD,
    NODE_BREAK, NODE_CONTINUE,
    NODE_POSTINC,
    NODE_DEC, NODE_POSTDEC,
    NODE_DEREF,
    NODE_ADDR,
    NODE_USE_NAMESPACE,
    NODE_INCDLL, NODE_DLLCALL,
    NODE_FTOA,
    NODE_TERNARY,
    NODE_ASM
} NodeType;

typedef struct ASTNode {
    NodeType type; struct ASTNode** c; int cc, cp;
    char* sv; char* sv2; long long iv; TokenType ts, mod; int usign, ptr, stc, inl, pub, line, col;
} ASTNode;

ASTNode* nalloc(NodeType t) {
    ASTNode* n = calloc(1,sizeof(ASTNode)); n->type=t; n->cp=8; n->c=malloc(8*sizeof(void*)); return n;
}
void nadd(ASTNode* p, ASTNode* ch) {
    if(p->cc>=p->cp){p->cp*=2;p->c=realloc(p->c,p->cp*sizeof(void*));}
    p->c[p->cc++]=ch;
}

// ── NodeGenerator: produces AST from tokens ──

typedef struct {
    TokenGenerator* tg;
    char libdir[512];
    char ns_prefix[1024];
    int ns_top;
} NodeGenerator;

static Token ng_peek(NodeGenerator* ng) { return TokenGenerator_peek(ng->tg); }
static Token ng_next(NodeGenerator* ng) { return TokenGenerator_next(ng->tg); }
static Token ng_expect(NodeGenerator* ng, TokenType ty) { return TokenGenerator_expect(ng->tg, ty); }

// forward declarations
FILE* search_include(char* name, char* libdir, char* path_out, int path_sz);
ASTNode* NodeGenerator_parseProgram(NodeGenerator* ng);
ASTNode* NodeGenerator_parseBlock(NodeGenerator*);
ASTNode* NodeGenerator_parseStmt(NodeGenerator*);
ASTNode* NodeGenerator_parseExpr(NodeGenerator*);
ASTNode* NodeGenerator_parseTypeDef(NodeGenerator* ng);

ASTNode* NodeGenerator_parseIncludeFile(NodeGenerator* ng, char* name) {
    char path[1024];
    FILE* f = search_include(name, ng->libdir, path, sizeof(path));
    if(!f) return NULL;
    static char* included[MAX_INCLUDE_DEPTH]; static int inc_count = 0;
    for(int i=0;i<inc_count;i++) if(!strcmp(included[i],path)){fclose(f);return NULL;}
    included[inc_count++] = strdup(path);
    fseek(f,0,SEEK_END); long fsz=ftell(f); rewind(f);
    if(fsz>MAX_SRC_SIZE){fprintf(stderr,"Include too large\n");fclose(f);return NULL;}
    char* buf=malloc(fsz+1); fread(buf,1,fsz,f); buf[fsz]=0; fclose(f);
    TokenGenerator tg; TokenGenerator_init(&tg, buf, ng->tg->ec);
    NodeGenerator sub; sub.tg = &tg; strcpy(sub.libdir, ng->libdir);
    ASTNode* prog = NodeGenerator_parseProgram(&sub);
    free(buf);
    return prog;
}

ASTNode* NodeGenerator_parseInclude(NodeGenerator* ng) {
    ng_expect(ng, TOK_INCLUDE);
    Token t = ng_expect(ng, TOK_STRING_LITERAL);
    ASTNode* n = nalloc(NODE_INCLUDE); n->sv = t.value;
    char* base = t.value;
    if(!strchr(base, '.')) {
        char buf[1032];
        snprintf(buf, sizeof(buf), "%s.hcsf", base);
        { ASTNode* sub = NodeGenerator_parseIncludeFile(ng, buf); if(sub) for(int i=0;i<sub->cc;i++) nadd(n, sub->c[i]); }
        snprintf(buf, sizeof(buf), "%s.hchf", base);
        { ASTNode* sub = NodeGenerator_parseIncludeFile(ng, buf); if(sub) for(int i=0;i<sub->cc;i++) nadd(n, sub->c[i]); }
    } else {
        { ASTNode* sub = NodeGenerator_parseIncludeFile(ng, base); if(sub) for(int i=0;i<sub->cc;i++) nadd(n, sub->c[i]); }
        char* sv_dup = strdup(base);
        char* dot = strrchr(sv_dup, '.');
        if(dot && !strcmp(dot, ".hcsf")) {
            strcpy(dot, ".hchf");
            ASTNode* sub = NodeGenerator_parseIncludeFile(ng, sv_dup);
            if(sub) for(int i=0;i<sub->cc;i++) nadd(n, sub->c[i]);
        }
        free(sv_dup);
    }
    return n;
}

ASTNode* NodeGenerator_parseDefine(NodeGenerator* ng) {
    ng_expect(ng, TOK_DEFINE);
    Token name = ng_expect(ng, TOK_IDENTIFIER);
    ASTNode* n = nalloc(NODE_DEFINE); n->sv = name.value;
    char buf[4096]; int pos = 0; buf[0] = 0; int depth = 0;
    while(ng_peek(ng).type != TOK_SEMICOLON && ng_peek(ng).type != TOK_EOF) {
        TokenType tt = ng_peek(ng).type;
        if(depth == 0 && (tt==TOK_INCLUDE||tt==TOK_FN||tt==TOK_FN||tt==TOK_EXTERN||tt==TOK_DEFINE||
           tt==TOK_UNDEFINED||tt==TOK_SHORT||tt==TOK_LONG||tt==TOK_SMALL||tt==TOK_BOOL||
           tt==TOK_INT||tt==TOK_FLOAT||tt==TOK_DOUBLE||tt==TOK_CHAR||tt==TOK_NONE||
           tt==TOK_USE||tt==TOK_NAMESPACE||tt==TOK_IF||tt==TOK_ELSE||tt==TOK_WHILE||
           tt==TOK_RET||tt==TOK_SYSOUT||tt==TOK_VAR))
            break;
        Token t = ng_next(ng);
        if(tt == TOK_LPAREN) depth++;
        else if(tt == TOK_RPAREN) depth--;
        if(pos) buf[pos++] = ' ';
        if(t.type == TOK_STRING_LITERAL && t.value) {
            buf[pos++] = '"';
            int sl = strlen(t.value);
            if(pos + sl >= 4095) break;
            memcpy(buf + pos, t.value, sl); pos += sl;
            buf[pos++] = '"';
        } else {
            const char* s = t.value ? t.value : tok_names[t.type];
            int sl = strlen(s);
            if(pos + sl >= 4095) break;
            memcpy(buf + pos, s, sl); pos += sl;
        }
    }
    buf[pos] = 0;
    if(ng_peek(ng).type == TOK_SEMICOLON) ng_next(ng);
    n->sv2 = strdup(buf);
    n->iv = atoll(buf);
    return n;
}

int is_type_tok(TokenType t) {
    return t==TOK_INT||t==TOK_FLOAT||t==TOK_DOUBLE||t==TOK_CHAR||t==TOK_BOOL||t==TOK_NONE
        ||t==TOK_UNDEFINED||t==TOK_SHORT||t==TOK_LONG||t==TOK_SMALL;
}

int is_type_name(Token t) {
    if(is_type_tok(t.type)) return 1;
    if(t.type==TOK_IDENTIFIER && t.value && find_struct_type(t.value)>=0) return 1;
    return 0;
}

ASTNode* parse_one_param(NodeGenerator* ng) {
    ASTNode* p = nalloc(NODE_PARAM);
    p->mod = TOK_EOF;
    while(1) {
        TokenType tt = ng_peek(ng).type;
        if(tt==TOK_UNDEFINED) { p->usign = 1; ng_next(ng); }
        else if(tt==TOK_SHORT||tt==TOK_LONG||tt==TOK_SMALL){ p->mod=tt; ng_next(ng); }
        else break;
    }
    if(ng_peek(ng).type == TOK_CONST) ng_next(ng);
    Token ty = ng_next(ng);
    if(!is_type_name(ty)) {
        if(p->mod != TOK_EOF && ty.type == TOK_IDENTIFIER) {
            p->ts = p->mod;
            p->sv = ty.value;
            return p;
        }
        if(p->usign && ty.type == TOK_IDENTIFIER) {
            p->ts = TOK_INT;
            p->sv = ty.value;
            return p;
        }
        error_at(ng->tg->ec, ty.line, ty.col, "type", "expected type, got %s", tok_names[ty.type]);;
    }
    p->ts = ty.type;
    if(ty.type==TOK_IDENTIFIER && ty.value) p->sv2 = strdup(ty.value);
    if(ng_peek(ng).type == TOK_LBRACKET) {
        ng_next(ng); ng_expect(ng, TOK_RBRACKET);
        p->ptr = 2;
    }
    if(!p->ptr && ng_peek(ng).type == TOK_STAR) { p->ptr = 1; ng_next(ng); }
    if(ng_peek(ng).type == TOK_IDENTIFIER) {
        Token nm = ng_next(ng);
        p->sv = nm.value;
    }
    return p;
}

ASTNode* NodeGenerator_parseParams(NodeGenerator* ng) {
    ASTNode* n = nalloc(NODE_PARAM);
    ng_expect(ng, TOK_LPAREN);
    if(ng_peek(ng).type == TOK_STAR) {
        ng_next(ng);
        ng_expect(ng, TOK_IDENTIFIER);
        if(ng_peek(ng).type == TOK_COLON) {
            ng_next(ng);
            if(ng_peek(ng).type == TOK_DOTDOTDOT) {
                ng_next(ng);
                ASTNode* p = nalloc(NODE_PARAM); p->ts = TOK_INT; p->ptr = 2; p->sv = strdup("argv");
                nadd(n, p);
            } else {
                if(ng_peek(ng).type == TOK_CONST) ng_next(ng);
                if(is_type_name(ng_peek(ng)))
                    nadd(n, parse_one_param(ng));
                while(ng_peek(ng).type == TOK_COMMA) {
                    ng_next(ng);
                    nadd(n, parse_one_param(ng));
                }
            }
        }
    } else {
        Token _t = ng_peek(ng);
        error_at(ng->tg->ec, _t.line, _t.col, "syntax", "expected *args: pattern in parameter list");
        while(ng_peek(ng).type != TOK_RPAREN && ng_peek(ng).type != TOK_EOF) ng_next(ng);
    }
    ng_expect(ng, TOK_RPAREN);
    return n;
}

ASTNode* NodeGenerator_parseFnDef(NodeGenerator* ng) {
    ASTNode* n = nalloc(NODE_FN_DEF);
    while(ng_peek(ng).type==TOK_STATIC||ng_peek(ng).type==TOK_INLINE||ng_peek(ng).type==TOK_PUB) {
        if(ng_peek(ng).type==TOK_STATIC){ng_next(ng);n->stc=1;}
        else if(ng_peek(ng).type==TOK_INLINE){ng_next(ng);n->inl=1;}
        else if(ng_peek(ng).type==TOK_PUB){ng_next(ng);n->pub=1;}
    }
    Token nm = ng_expect(ng, TOK_IDENTIFIER);
    if(ng->ns_prefix[0]) {
        char* buf = malloc(strlen(ng->ns_prefix) + strlen(nm.value) + 1);
        sprintf(buf, "%s%s", ng->ns_prefix, nm.value);
        n->sv = buf;
    } else n->sv = nm.value;
    nadd(n, NodeGenerator_parseParams(ng));
    if(ng_peek(ng).type == TOK_SEMICOLON) {
        ng_next(ng);
        n->type = NODE_EXTERN_FN_DECL;
        return n;
    }
    nadd(n, NodeGenerator_parseBlock(ng));
    return n;
}

ASTNode* NodeGenerator_parseBlock(NodeGenerator* ng) {
    ASTNode* n = nalloc(NODE_BLOCK);
    ng_expect(ng, TOK_LBRACE);
    while(ng_peek(ng).type!=TOK_RBRACE && ng_peek(ng).type!=TOK_EOF) {
        ASTNode* s = NodeGenerator_parseStmt(ng); if(s) nadd(n,s);
    }
    ng_expect(ng, TOK_RBRACE); return n;
}

ASTNode* NodeGenerator_parseVarDecl(NodeGenerator* ng) {
    ASTNode* n = nalloc(NODE_VAR_DECL); n->mod = TOK_EOF;
    n->line = ng_peek(ng).line; n->col = ng_peek(ng).col;
    while(1) {
        TokenType tt = ng_peek(ng).type;
        if(tt==TOK_STATIC) { n->stc=1; ng_next(ng); }
        else if(tt==TOK_PUB) { n->pub=1; ng_next(ng); }
        else if(tt==TOK_UNDEFINED) { n->usign = 1; ng_next(ng); }
        else if(tt==TOK_SHORT||tt==TOK_LONG||tt==TOK_SMALL){ n->mod=tt; ng_next(ng); }
        else break;
    }
    Token ttok = ng_peek(ng);
    if(ttok.type==TOK_INT||ttok.type==TOK_FLOAT||ttok.type==TOK_DOUBLE||ttok.type==TOK_CHAR||ttok.type==TOK_BOOL||
       ttok.type==TOK_NONE||ttok.type==TOK_SHORT||ttok.type==TOK_LONG||ttok.type==TOK_SMALL){
        n->ts=ttok.type; ng_next(ng);
        if(ttok.type==TOK_SHORT||ttok.type==TOK_LONG||ttok.type==TOK_SMALL) { if(n->mod==TOK_EOF) n->mod=ttok.type; }
    } else if(ttok.type==TOK_IDENTIFIER && ttok.value && find_struct_type(ttok.value)>=0) {
        Token t = ng_next(ng); n->sv2 = strdup(t.value);
    } else if(ttok.type==TOK_VAR && (n->mod != TOK_EOF || n->usign)) {
        n->ts = n->mod != TOK_EOF ? n->mod : TOK_INT;
    } else {
        { Token _t=ng_peek(ng); error_at(ng->tg->ec, _t.line, _t.col, "type", "expected type, got %s", tok_names[_t.type]); }
    }
    if(ng_peek(ng).type == TOK_FN) {
        n->type = NODE_FN_DEF;
        ng_next(ng);
        Token nm = ng_expect(ng, TOK_IDENTIFIER);
        if(ng->ns_prefix[0]) {
            char* buf = malloc(strlen(ng->ns_prefix) + strlen(nm.value) + 1);
            sprintf(buf, "%s%s", ng->ns_prefix, nm.value);
            n->sv = buf;
        } else n->sv = nm.value;
        nadd(n, NodeGenerator_parseParams(ng));
        if(ng_peek(ng).type == TOK_SEMICOLON) {
            ng_next(ng);
            n->type = NODE_EXTERN_FN_DECL;
        } else {
            nadd(n, NodeGenerator_parseBlock(ng));
        }
        return n;
    }
    ng_expect(ng, TOK_VAR);
    if(ng_peek(ng).type == TOK_FN) {
        ng_next(ng);
        n->type = NODE_FN_DEF;
        Token nm = ng_expect(ng, TOK_IDENTIFIER);
        n->sv = nm.value;
        nadd(n, NodeGenerator_parseParams(ng));
        if(ng_peek(ng).type == TOK_SEMICOLON) {
            ng_next(ng);
            n->type = NODE_EXTERN_FN_DECL;
        } else {
            nadd(n, NodeGenerator_parseBlock(ng));
        }
        return n;
    }
    Token nm = ng_expect(ng, TOK_IDENTIFIER); n->sv = nm.value;
    if(ng_peek(ng).type==TOK_STAR){n->ptr=1;ng_next(ng);}
    if(ng_peek(ng).type==TOK_LBRACKET){
        ng_next(ng); Token sz = ng_expect(ng, TOK_INT_LITERAL);
        n->iv = sz.int_val; ng_expect(ng, TOK_RBRACKET);
    }
    if(ng_peek(ng).type==TOK_EQUALS){ng_next(ng);nadd(n,NodeGenerator_parseExpr(ng));}
    ng_expect(ng, TOK_SEMICOLON);
    if(n->ts == TOK_NONE) { error_at(ng->tg->ec, n->line, n->col, "type", "cannot declare variable of type 'none'"); }
    return n;
}

ASTNode* NodeGenerator_parseAtom(NodeGenerator* ng) {
    Token t = ng_peek(ng);
    if(t.type==TOK_INT_LITERAL){ng_next(ng);ASTNode*n=nalloc(NODE_INT_LITERAL);n->iv=t.int_val;free(t.value);return n;}
    if(t.type==TOK_FLOAT_LITERAL){ng_next(ng);ASTNode*n=nalloc(NODE_FLOAT_LITERAL);n->iv=t.int_val;free(t.value);return n;}
    if(t.type==TOK_TRUE){ng_next(ng);ASTNode*n=nalloc(NODE_INT_LITERAL);n->iv=1;return n;}
    if(t.type==TOK_FALSE){ng_next(ng);ASTNode*n=nalloc(NODE_INT_LITERAL);n->iv=0;return n;}
    if(t.type==TOK_STRING_LITERAL){ng_next(ng);ASTNode*n=nalloc(NODE_STRING_LITERAL);n->sv=t.value;return n;}
    if(t.type==TOK_LPAREN){ng_next(ng);ASTNode*n=NodeGenerator_parseExpr(ng);ng_expect(ng,TOK_RPAREN);return n;}
    if(t.type==TOK_FLOAT){
        ng_next(ng);
        if(ng_peek(ng).type==TOK_LPAREN){
            ng_next(ng);ASTNode*n=nalloc(NODE_FTOA);
            nadd(n,NodeGenerator_parseExpr(ng));ng_expect(ng,TOK_RPAREN);return n;
        }
        error_at(ng->tg->ec,t.line,t.col,"syntax","unexpected keyword 'float'");return NULL;
    }
    if(t.type==TOK_FN){ng_next(ng);ASTNode*c=NodeGenerator_parseAtom(ng);c->inl=1;return c;}
    if(t.type==TOK_SIZEOF){ng_next(ng);ng_expect(ng,TOK_LPAREN);
        int sz=8;TokenType mod=TOK_EOF;
        while(1){TokenType tt=ng_peek(ng).type;if(tt==TOK_UNDEFINED){ng_next(ng);}
        else if(tt==TOK_SHORT||tt==TOK_SMALL){mod=tt;ng_next(ng);}else break;}
        if(ng_peek(ng).type!=TOK_RPAREN){
            TokenType tt=ng_peek(ng).type;
            if(is_type_tok(tt)){ng_next(ng);}
            else if(tt==TOK_IDENTIFIER&&ng_peek(ng).value&&find_struct_type(ng_peek(ng).value)>=0){
                Token t2=ng_next(ng);int si=find_struct_type(t2.value);sz=struct_types[si].size;mod=TOK_EOF;
            }else{NodeGenerator_parseExpr(ng);}
        }
        ng_expect(ng,TOK_RPAREN);
        if(mod==TOK_SMALL)sz=1;else if(mod==TOK_SHORT)sz=2;
        ASTNode*n=nalloc(NODE_INT_LITERAL);n->iv=sz;return n;}
    if(t.type==TOK_IDENTIFIER){
        ng_next(ng); char* idname = strdup(t.value);
        if(ng_peek(ng).type==TOK_LPAREN){
            ng_expect(ng,TOK_LPAREN); ASTNode*n=nalloc(NODE_FUNC_CALL);n->sv=idname;n->line=t.line;n->col=t.col;
            if(ng_peek(ng).type!=TOK_RPAREN) nadd(n,NodeGenerator_parseExpr(ng));
            while(ng_peek(ng).type==TOK_COMMA){ng_next(ng);nadd(n,NodeGenerator_parseExpr(ng));}
            ng_expect(ng,TOK_RPAREN); return n;
        }
        if(ng_peek(ng).type==TOK_DOT){
            ng_next(ng);
            Token prop = ng_expect(ng, TOK_IDENTIFIER);
            ASTNode* n=nalloc(NODE_DOT_ACCESS); n->sv=strdup(prop.value);
            ASTNode* left=nalloc(NODE_IDENTIFIER); left->sv=strdup(idname);
            nadd(n, left);
            if(ng_peek(ng).type==TOK_LPAREN){
                ng_expect(ng,TOK_LPAREN);
                char* fname=malloc(strlen(idname)+strlen(prop.value)+2);
                sprintf(fname,"%s.%s",idname,prop.value);
                ASTNode* call=nalloc(NODE_FUNC_CALL); call->sv=fname;
                if(ng_peek(ng).type!=TOK_RPAREN) nadd(call,NodeGenerator_parseExpr(ng));
                while(ng_peek(ng).type==TOK_COMMA){ng_next(ng);nadd(call,NodeGenerator_parseExpr(ng));}
                ng_expect(ng,TOK_RPAREN); return call;
            }
            return n;
        }
        if(ng_peek(ng).type==TOK_COLON){
            ng_next(ng); Token fn=ng_expect(ng,TOK_IDENTIFIER); ng_expect(ng,TOK_LPAREN);
            char* buf=malloc(strlen(idname)+strlen(fn.value)+2);
            sprintf(buf,"%s:%s",idname,fn.value); free(idname);
            ASTNode*n=nalloc(NODE_MODULE_CALL);n->sv=buf;n->line=t.line;n->col=t.col;
            if(ng_peek(ng).type!=TOK_RPAREN)nadd(n,NodeGenerator_parseExpr(ng));
            while(ng_peek(ng).type==TOK_COMMA){ng_next(ng);nadd(n,NodeGenerator_parseExpr(ng));}
            ng_expect(ng,TOK_RPAREN); return n;
        }
        if(ng_peek(ng).type==TOK_LBRACKET){
            ASTNode* n = nalloc(NODE_ARRAY_ACCESS); n->sv = idname;
            ng_next(ng);
            nadd(n, NodeGenerator_parseExpr(ng));
            ng_expect(ng, TOK_RBRACKET);
            if(ng_peek(ng).type==TOK_PLUSPLUS){ng_next(ng);ASTNode*inc=nalloc(NODE_POSTINC);nadd(inc,n);return inc;}
            if(ng_peek(ng).type==TOK_MINUSMINUS){ng_next(ng);ASTNode*dec=nalloc(NODE_POSTDEC);nadd(dec,n);return dec;}
            if(ng_peek(ng).type==TOK_DOT){
                ng_next(ng);
                Token prop = ng_expect(ng, TOK_IDENTIFIER);
                ASTNode* dot = nalloc(NODE_DOT_ACCESS); dot->sv = strdup(prop.value);
                nadd(dot, n);
                if(ng_peek(ng).type==TOK_LPAREN){
                    ng_expect(ng,TOK_LPAREN);
                    char* fname=malloc(strlen(idname)+strlen(prop.value)+2);
                    sprintf(fname,"%s.%s",idname,prop.value);
                    ASTNode* call=nalloc(NODE_FUNC_CALL); call->sv=fname;
                    if(ng_peek(ng).type!=TOK_RPAREN) nadd(call,NodeGenerator_parseExpr(ng));
                    while(ng_peek(ng).type==TOK_COMMA){ng_next(ng);nadd(call,NodeGenerator_parseExpr(ng));}
                    ng_expect(ng,TOK_RPAREN); return call;
                }
                return dot;
            }
            return n;
        }
        ASTNode*n=nalloc(NODE_IDENTIFIER);n->sv=idname;n->line=t.line;n->col=t.col;
        if(ng_peek(ng).type==TOK_PLUSPLUS){ng_next(ng);ASTNode*inc=nalloc(NODE_POSTINC);nadd(inc,n);return inc;}
        if(ng_peek(ng).type==TOK_MINUSMINUS){ng_next(ng);ASTNode*dec=nalloc(NODE_POSTDEC);nadd(dec,n);return dec;}
        return n;
    }
    error_at(ng->tg->ec, t.line, t.col, "unexpected", "unexpected '%s'", tok_names[t.type]);
    return NULL;
}

ASTNode* NodeGenerator_parseUnary(NodeGenerator* ng) {
    Token t = ng_peek(ng);
    if(t.type == TOK_PLUSPLUS) {
        ng_next(ng);
        ASTNode* inc = nalloc(NODE_POSTINC); // prefix, but same gen handles both
        nadd(inc, NodeGenerator_parseUnary(ng));
        return inc;
    }
    if(t.type == TOK_MINUSMINUS) {
        ng_next(ng);
        ASTNode* dec = nalloc(NODE_POSTDEC); // prefix, but same gen handles both
        nadd(dec, NodeGenerator_parseUnary(ng));
        return dec;
    }
    if(t.type == TOK_MINUS) {
        ng_next(ng);
        ASTNode* n = NodeGenerator_parseUnary(ng);
        ASTNode* sub = nalloc(NODE_SUB);
        ASTNode* zero = nalloc(NODE_INT_LITERAL); zero->iv = 0;
        nadd(sub, zero); nadd(sub, n);
        return sub;
    }
    if(t.type == TOK_BANG) {
        ng_next(ng);
        ASTNode* n = NodeGenerator_parseUnary(ng);
        ASTNode* eq = nalloc(NODE_EQEQ);
        nadd(eq, n);
        ASTNode* zero = nalloc(NODE_INT_LITERAL); zero->iv = 0;
        nadd(eq, zero);
        return eq;
    }
    if(t.type == TOK_STAR) {
        ng_next(ng);
        ASTNode* deref = nalloc(NODE_DEREF);
        nadd(deref, NodeGenerator_parseUnary(ng));
        return deref;
    }
    if(t.type == TOK_BITAND) {
        ng_next(ng);
        ASTNode* addr = nalloc(NODE_ADDR);
        nadd(addr, NodeGenerator_parseUnary(ng));
        return addr;
    }
    if(t.type == TOK_TILDE) {
        ng_next(ng);
        ASTNode* n = nalloc(NODE_BITNOT);
        nadd(n, NodeGenerator_parseUnary(ng));
        return n;
    }
    return NodeGenerator_parseAtom(ng);
}

ASTNode* NodeGenerator_parseMultiplicative(NodeGenerator* ng) {
    ASTNode* n = NodeGenerator_parseUnary(ng);
    while(1) {
        TokenType tt = ng_peek(ng).type;
        if(tt == TOK_STAR) {
            ng_next(ng);
            ASTNode* a = nalloc(NODE_MUL);
            nadd(a, n); nadd(a, NodeGenerator_parseUnary(ng));
            n = a;
        } else if(tt == TOK_SLASH) {
            ng_next(ng);
            ASTNode* a = nalloc(NODE_DIV);
            nadd(a, n); nadd(a, NodeGenerator_parseUnary(ng));
            n = a;
        } else if(tt == TOK_MOD) {
            ng_next(ng);
            ASTNode* a = nalloc(NODE_MOD);
            nadd(a, n); nadd(a, NodeGenerator_parseUnary(ng));
            n = a;
        } else break;
    }
    return n;
}

ASTNode* NodeGenerator_parseAdditive(NodeGenerator* ng) {
    ASTNode* n = NodeGenerator_parseMultiplicative(ng);
    while(1) {
        TokenType tt = ng_peek(ng).type;
        if(tt == TOK_PLUS) {
            ng_next(ng);
            ASTNode* a = nalloc(NODE_ADD);
            nadd(a, n); nadd(a, NodeGenerator_parseMultiplicative(ng));
            n = a;
        } else if(tt == TOK_MINUS) {
            ng_next(ng);
            ASTNode* a = nalloc(NODE_SUB);
            nadd(a, n); nadd(a, NodeGenerator_parseMultiplicative(ng));
            n = a;
        } else break;
    }
    return n;
}
ASTNode* NodeGenerator_parseShift(NodeGenerator* ng);
ASTNode* NodeGenerator_parseBitAnd(NodeGenerator* ng);
ASTNode* NodeGenerator_parseBitOr(NodeGenerator* ng);
ASTNode* NodeGenerator_parseTernary(NodeGenerator* ng);

ASTNode* NodeGenerator_parseCompare(NodeGenerator* ng) {
    ASTNode* n = NodeGenerator_parseShift(ng);
    while(1) {
        TokenType tt = ng_peek(ng).type;
        if(tt == TOK_EQEQ) {
            ng_next(ng); ASTNode* a = nalloc(NODE_EQEQ);
            nadd(a, n); nadd(a, NodeGenerator_parseShift(ng)); n = a;
        } else if(tt == TOK_LT) {
            ng_next(ng); ASTNode* a = nalloc(NODE_LT);
            nadd(a, n); nadd(a, NodeGenerator_parseShift(ng)); n = a;
        } else if(tt == TOK_GT) {
            ng_next(ng); ASTNode* a = nalloc(NODE_GT);
            nadd(a, n); nadd(a, NodeGenerator_parseShift(ng)); n = a;
        } else if(tt == TOK_NOTEQ) {
            ng_next(ng); ASTNode* a = nalloc(NODE_NE);
            nadd(a, n); nadd(a, NodeGenerator_parseShift(ng)); n = a;
        } else if(tt == TOK_GTE) {
            ng_next(ng); ASTNode* a = nalloc(NODE_GE);
            nadd(a, n); nadd(a, NodeGenerator_parseShift(ng)); n = a;
        } else if(tt == TOK_LTE) {
            ng_next(ng); ASTNode* a = nalloc(NODE_LE);
            nadd(a, n); nadd(a, NodeGenerator_parseShift(ng)); n = a;
        } else break;
    }
    return n;
}

ASTNode* NodeGenerator_parseShift(NodeGenerator* ng) {
    ASTNode* n = NodeGenerator_parseAdditive(ng);
    while(1) {
        TokenType tt = ng_peek(ng).type;
        if(tt == TOK_SHR) {
            ng_next(ng); ASTNode* a = nalloc(NODE_SHR);
            nadd(a, n); nadd(a, NodeGenerator_parseAdditive(ng)); n = a;
        } else if(tt == TOK_SHL) {
            ng_next(ng); ASTNode* a = nalloc(NODE_SHL);
            nadd(a, n); nadd(a, NodeGenerator_parseAdditive(ng)); n = a;
        } else break;
    }
    return n;
}

ASTNode* NodeGenerator_parseLogAnd(NodeGenerator* ng) {
    ASTNode* n = NodeGenerator_parseBitOr(ng);
    while(ng_peek(ng).type == TOK_AND) {
        ng_next(ng);
        ASTNode* a = nalloc(NODE_AND);
        nadd(a, n); nadd(a, NodeGenerator_parseBitOr(ng));
        n = a;
    }
    return n;
}

ASTNode* NodeGenerator_parseBitAnd(NodeGenerator* ng) {
    ASTNode* n = NodeGenerator_parseCompare(ng);
    while(ng_peek(ng).type == TOK_BITAND) {
        ng_next(ng);
        ASTNode* a = nalloc(NODE_BITAND);
        nadd(a, n); nadd(a, NodeGenerator_parseCompare(ng));
        n = a;
    }
    return n;
}

ASTNode* NodeGenerator_parseBitXor(NodeGenerator* ng) {
    ASTNode* n = NodeGenerator_parseBitAnd(ng);
    while(ng_peek(ng).type == TOK_XOR) {
        ng_next(ng);
        ASTNode* a = nalloc(NODE_XOR);
        nadd(a, n); nadd(a, NodeGenerator_parseBitAnd(ng));
        n = a;
    }
    return n;
}

ASTNode* NodeGenerator_parseBitOr(NodeGenerator* ng) {
    ASTNode* n = NodeGenerator_parseBitXor(ng);
    while(ng_peek(ng).type == TOK_PIPE) {
        ng_next(ng);
        ASTNode* a = nalloc(NODE_BITOR);
        nadd(a, n); nadd(a, NodeGenerator_parseBitXor(ng));
        n = a;
    }
    return n;
}

ASTNode* NodeGenerator_parseLogOr(NodeGenerator* ng) {
    ASTNode* n = NodeGenerator_parseLogAnd(ng);
    while(ng_peek(ng).type == TOK_OR) {
        ng_next(ng);
        ASTNode* a = nalloc(NODE_OR);
        nadd(a, n); nadd(a, NodeGenerator_parseLogAnd(ng));
        n = a;
    }
    return n;
}

ASTNode* NodeGenerator_parseTernary(NodeGenerator* ng) {
    ASTNode* n = NodeGenerator_parseLogOr(ng);
    if(ng_peek(ng).type == TOK_QUESTION) {
        ng_next(ng);
        ASTNode* a = nalloc(NODE_TERNARY);
        nadd(a, n);
        nadd(a, NodeGenerator_parseExpr(ng));
        ng_expect(ng, TOK_COLON);
        nadd(a, NodeGenerator_parseTernary(ng));
        n = a;
    }
    return n;
}

ASTNode* NodeGenerator_parseExpr(NodeGenerator* ng) {
    ASTNode* n = NodeGenerator_parseTernary(ng);
    TokenType tt = ng_peek(ng).type;
    if(tt == TOK_EQUALS) {
        if(n->type != NODE_IDENTIFIER && n->type != NODE_DOT_ACCESS && n->type != NODE_ARRAY_ACCESS && n->type != NODE_DEREF) {
            { Token _t=ng_peek(ng); error_at(ng->tg->ec, _t.line, _t.col, "syntax", "left side of = must be an identifier"); }
        }
        ng_next(ng);
        ASTNode* a = nalloc(NODE_ASSIGN);
        nadd(a, n); nadd(a, NodeGenerator_parseExpr(ng));
        return a;
    }
    if(tt == TOK_PLUSEQUAL || tt == TOK_MINUSEQUAL || tt == TOK_MULTEQUAL || tt == TOK_DIVEQUAL) {
        if(n->type != NODE_IDENTIFIER) {
            { Token _t=ng_peek(ng); error_at(ng->tg->ec, _t.line, _t.col, "syntax", "left side of compound assign must be an identifier"); }
        }
        ng_next(ng);
        ASTNode* a = nalloc(NODE_ASSIGN);
        ASTNode* left2 = nalloc(NODE_IDENTIFIER); left2->sv = strdup(n->sv);
        ASTNode* op;
        if(tt == TOK_PLUSEQUAL) { op = nalloc(NODE_ADD); }
        else if(tt == TOK_MINUSEQUAL) { op = nalloc(NODE_SUB); }
        else if(tt == TOK_MULTEQUAL) { op = nalloc(NODE_MUL); }
        else { op = nalloc(NODE_DIV); }
        nadd(op, left2); nadd(op, NodeGenerator_parseExpr(ng));
        nadd(a, n); nadd(a, op);
        return a;
    }
    return n;
}

ASTNode* NodeGenerator_parseIf(NodeGenerator* ng) {
    ng_next(ng);
    ng_expect(ng, TOK_LPAREN);
    ASTNode* n = nalloc(NODE_IF);
    nadd(n, NodeGenerator_parseExpr(ng));
    ng_expect(ng, TOK_RPAREN);
    if(ng_peek(ng).type == TOK_LBRACE) {
        nadd(n, NodeGenerator_parseBlock(ng));
    } else {
        ASTNode* block = nalloc(NODE_BLOCK);
        ASTNode* stmt = NodeGenerator_parseStmt(ng);
        if(stmt) nadd(block, stmt);
        nadd(n, block);
    }
    if(ng_peek(ng).type == TOK_ELSE) {
        ng_next(ng);
        if(ng_peek(ng).type == TOK_IF) {
            nadd(n, NodeGenerator_parseIf(ng));
        } else if(ng_peek(ng).type == TOK_LBRACE) {
            nadd(n, NodeGenerator_parseBlock(ng));
        } else {
            ASTNode* block = nalloc(NODE_BLOCK);
            ASTNode* stmt = NodeGenerator_parseStmt(ng);
            if(stmt) nadd(block, stmt);
            nadd(n, block);
        }
    }
    return n;
}

ASTNode* NodeGenerator_parseForInitVar(NodeGenerator* ng) {
    ASTNode* n = nalloc(NODE_VAR_DECL); n->mod = TOK_EOF;
    n->line = ng_peek(ng).line; n->col = ng_peek(ng).col;
    while(1) {
        TokenType tt = ng_peek(ng).type;
        if(tt==TOK_UNDEFINED||tt==TOK_SHORT||tt==TOK_LONG||tt==TOK_SMALL){ n->mod=tt; ng_next(ng); }
        else break;
    }
    Token ttok = ng_peek(ng);
    if(ttok.type==TOK_INT||ttok.type==TOK_FLOAT||ttok.type==TOK_DOUBLE||ttok.type==TOK_CHAR||ttok.type==TOK_BOOL||
       ttok.type==TOK_NONE||ttok.type==TOK_UNDEFINED||ttok.type==TOK_SHORT||ttok.type==TOK_LONG||ttok.type==TOK_SMALL){
        n->ts=ttok.type; ng_next(ng);
    } else if(ttok.type==TOK_IDENTIFIER && ttok.value && find_struct_type(ttok.value)>=0) {
        Token t = ng_next(ng); n->sv2 = strdup(t.value);
    } else if(ttok.type==TOK_VAR && n->mod != TOK_EOF) {
        n->ts = n->mod;
    } else { Token _t=ng_peek(ng); error_at(ng->tg->ec, _t.line, _t.col, "type", "expected type"); }
    ng_expect(ng, TOK_VAR);
    Token nm = ng_expect(ng, TOK_IDENTIFIER); n->sv = nm.value;
    if(ng_peek(ng).type==TOK_STAR){n->ptr=1;ng_next(ng);}
    if(ng_peek(ng).type==TOK_LBRACKET){
        ng_next(ng); Token sz = ng_expect(ng, TOK_INT_LITERAL);
        n->iv = sz.int_val; ng_expect(ng, TOK_RBRACKET);
    }
    if(ng_peek(ng).type==TOK_EQUALS){ng_next(ng);nadd(n,NodeGenerator_parseExpr(ng));}
    ng_expect(ng, TOK_SEMICOLON);
    if(n->ts == TOK_NONE) { error_at(ng->tg->ec, n->line, n->col, "type", "cannot declare variable of type 'none'"); }
    return n;
}

ASTNode* NodeGenerator_parseFor(NodeGenerator* ng) {
    ng_next(ng);
    ng_expect(ng, TOK_LPAREN);
    ASTNode* n = nalloc(NODE_FOR);
    TokenType pt = ng_peek(ng).type;
    if(pt == TOK_SEMICOLON) {
        nadd(n, NULL);
    } else if(pt==TOK_UNDEFINED||pt==TOK_SHORT||pt==TOK_LONG||pt==TOK_SMALL||pt==TOK_BOOL||
              pt==TOK_INT||pt==TOK_FLOAT||pt==TOK_DOUBLE||pt==TOK_CHAR) {
        ASTNode* block = nalloc(NODE_BLOCK);
        nadd(block, NodeGenerator_parseForInitVar(ng));
        nadd(n, block);
    } else if(pt==TOK_IDENTIFIER && ng_peek(ng).value && find_struct_type(ng_peek(ng).value)>=0) {
        ASTNode* block = nalloc(NODE_BLOCK);
        nadd(block, NodeGenerator_parseForInitVar(ng));
        nadd(n, block);
    } else {
        ASTNode* block = nalloc(NODE_BLOCK);
        nadd(block, NodeGenerator_parseExpr(ng));
        ng_expect(ng, TOK_SEMICOLON);
        nadd(n, block);
    }
    if(ng_peek(ng).type == TOK_SEMICOLON) {
        nadd(n, NULL);
        ng_next(ng);
    } else {
        nadd(n, NodeGenerator_parseExpr(ng));
        ng_expect(ng, TOK_SEMICOLON);
    }
    if(ng_peek(ng).type == TOK_RPAREN) {
        nadd(n, NULL);
    } else {
        ASTNode* block = nalloc(NODE_BLOCK);
        nadd(block, NodeGenerator_parseExpr(ng));
        nadd(n, block);
    }
    ng_expect(ng, TOK_RPAREN);
    if(ng_peek(ng).type == TOK_LBRACE) {
        nadd(n, NodeGenerator_parseBlock(ng));
    } else {
        ASTNode* block = nalloc(NODE_BLOCK);
        ASTNode* stmt = NodeGenerator_parseStmt(ng);
        if(stmt) nadd(block, stmt);
        nadd(n, block);
    }
    return n;
}

ASTNode* NodeGenerator_parseWhile(NodeGenerator* ng) {
    ng_next(ng);
    ng_expect(ng, TOK_LPAREN);
    ASTNode* n = nalloc(NODE_WHILE);
    nadd(n, NodeGenerator_parseExpr(ng));
    ng_expect(ng, TOK_RPAREN);
    if(ng_peek(ng).type == TOK_LBRACE) {
        nadd(n, NodeGenerator_parseBlock(ng));
    } else {
        ASTNode* block = nalloc(NODE_BLOCK);
        ASTNode* stmt = NodeGenerator_parseStmt(ng);
        if(stmt) nadd(block, stmt);
        nadd(n, block);
    }
    return n;
}

ASTNode* NodeGenerator_parseStmt(NodeGenerator* ng) {
    Token t = ng_peek(ng);
    if(t.type==TOK_SEMICOLON){ng_next(ng);return NULL;}
    if(t.type==TOK_STATIC || t.type==TOK_PUB || t.type==TOK_UNDEFINED||t.type==TOK_SHORT||t.type==TOK_LONG||t.type==TOK_SMALL||t.type==TOK_BOOL||
        t.type==TOK_INT||t.type==TOK_FLOAT||t.type==TOK_DOUBLE||t.type==TOK_CHAR||t.type==TOK_NONE)
        return NodeGenerator_parseVarDecl(ng);
    if(t.type==TOK_IDENTIFIER && t.value && find_struct_type(t.value)>=0)
        return NodeGenerator_parseVarDecl(ng);
    if(t.type==TOK_RET){ng_next(ng);ASTNode*n=nalloc(NODE_RETURN);
        if(ng_peek(ng).type!=TOK_SEMICOLON)nadd(n,NodeGenerator_parseExpr(ng));
        ng_expect(ng,TOK_SEMICOLON);return n;}
    if(t.type==TOK_SYSOUT){ng_next(ng);ng_expect(ng,TOK_LPAREN);ASTNode*n=nalloc(NODE_SYSOUT_CALL);
        if(ng_peek(ng).type!=TOK_RPAREN)nadd(n,NodeGenerator_parseExpr(ng));
        ng_expect(ng,TOK_RPAREN);ng_expect(ng,TOK_SEMICOLON);return n;}
    if(t.type==TOK_BREAK){ng_next(ng);ASTNode*n=nalloc(NODE_BREAK);ng_expect(ng,TOK_SEMICOLON);return n;}
    if(t.type==TOK_CONTINUE){ng_next(ng);ASTNode*n=nalloc(NODE_CONTINUE);ng_expect(ng,TOK_SEMICOLON);return n;}
    if(t.type==TOK_INCDLL){
        ng_next(ng); Token dll = ng_expect(ng, TOK_STRING_LITERAL);
        ng_expect(ng, TOK_SEMICOLON);
        ASTNode* n = nalloc(NODE_INCDLL); n->sv = dll.value; return n;
    }
    if(t.type==TOK_DLLCALL){
        ng_next(ng); Token fname = ng_expect(ng, TOK_IDENTIFIER);
        ng_expect(ng, TOK_LPAREN);
        ASTNode* n = nalloc(NODE_DLLCALL); n->sv = fname.value; n->line = fname.line; n->col = fname.col;
        if(ng_peek(ng).type != TOK_RPAREN) nadd(n, NodeGenerator_parseExpr(ng));
        while(ng_peek(ng).type == TOK_COMMA) { ng_next(ng); nadd(n, NodeGenerator_parseExpr(ng)); }
        ng_expect(ng, TOK_RPAREN); ng_expect(ng, TOK_SEMICOLON); return n;
    }
    if(t.type==TOK_IF) return NodeGenerator_parseIf(ng);
    if(t.type==TOK_WHILE) return NodeGenerator_parseWhile(ng);
    if(t.type==TOK_FOR) return NodeGenerator_parseFor(ng);
    if(t.type==TOK_FN){Token _e=t;error_at(ng->tg->ec,_e.line,_e.col,"type","expected return type before 'fn'");ng_next(ng);return NodeGenerator_parseFnDef(ng);}
    if(t.type==TOK_ASM){ng_next(ng);ng_expect(ng,TOK_LPAREN);Token a=ng_expect(ng,TOK_STRING_LITERAL);ng_expect(ng,TOK_RPAREN);ng_expect(ng,TOK_SEMICOLON);ASTNode*n=nalloc(NODE_ASM);n->sv=a.value;return n;}
    ASTNode* n=NodeGenerator_parseExpr(ng);ng_expect(ng,TOK_SEMICOLON);return n;
}

ASTNode* NodeGenerator_parseTypeDef(NodeGenerator* ng) {
    ng_next(ng);
    ng_expect(ng, TOK_LBRACE);
    ASTNode* n = nalloc(NODE_TYPEOF_DEF);
    while(ng_peek(ng).type != TOK_RBRACE && ng_peek(ng).type != TOK_EOF) {
        TokenType mod = TOK_EOF;
        TokenType pt = ng_peek(ng).type;
        if(pt==TOK_UNDEFINED||pt==TOK_SHORT||pt==TOK_LONG||pt==TOK_SMALL) {
            mod = pt; ng_next(ng);
        }
        if(ng_peek(ng).type == TOK_CONST) { ng_next(ng); }
        Token ty = ng_peek(ng);
        if(!is_type_tok(ty.type)) {
            error_at(ng->tg->ec, ty.line, ty.col, "type", "expected type in typeof field");
        }
        ng_next(ng);
        int is_ptr = 0;
        if(ng_peek(ng).type == TOK_STAR) { is_ptr = 1; ng_next(ng); }
        Token nm = ng_expect(ng, TOK_IDENTIFIER);
        int arr_count = 0;
        if(ng_peek(ng).type == TOK_LBRACKET) {
            ng_next(ng); Token sz = ng_expect(ng, TOK_INT_LITERAL);
            arr_count = (int)sz.int_val; ng_expect(ng, TOK_RBRACKET);
        }
        ng_expect(ng, TOK_SEMICOLON);
        ASTNode* field = nalloc(NODE_PARAM);
        field->sv = nm.value; field->ts = ty.type; field->mod = mod; field->ptr = is_ptr; field->iv = arr_count;
        nadd(n, field);
    }
    ng_expect(ng, TOK_RBRACE);
    Token name = ng_expect(ng, TOK_IDENTIFIER);
    n->sv = name.value;
    ng_expect(ng, TOK_SEMICOLON);
    int si = add_struct_type(n->sv);
    int offset = 0;
    for(int i=0;i<n->cc;i++) {
        ASTNode* f = n->c[i];
        int size = 8;
        if(f->ptr) size = 8;
        else if(f->mod == TOK_SHORT) size = 2;
        else if(f->mod == TOK_SMALL) size = 1;
        int ac = (int)f->iv;
        if(ac < 1) ac = 1;
        int total = size * ac;
        struct_types[si].fields[struct_types[si].fcount].name = strdup(f->sv);
        struct_types[si].fields[struct_types[si].fcount].offset = offset;
        struct_types[si].fields[struct_types[si].fcount].size = size;
        struct_types[si].fields[struct_types[si].fcount].array_count = ac;
        struct_types[si].fcount++;
        offset += total;
    }
    struct_types[si].size = offset;
    return n;
}

ASTNode* NodeGenerator_parseProgram(NodeGenerator* ng) {
    ASTNode* prog = nalloc(NODE_PROGRAM);
    while(ng_peek(ng).type != TOK_EOF) {
        TokenType tt = ng_peek(ng).type;
        if(tt==TOK_INCLUDE) {
            ASTNode* inc = NodeGenerator_parseInclude(ng);
            for(int i=0;i<inc->cc;i++) nadd(prog, inc->c[i]);
        } else if(tt==TOK_FN){Token _e=ng_peek(ng);error_at(ng->tg->ec,_e.line,_e.col,"type","expected return type before 'fn'");ng_next(ng);nadd(prog, NodeGenerator_parseFnDef(ng));}
        else if(tt==TOK_EXTERN){
            ng_next(ng);
            if(ng_peek(ng).type == TOK_NAMESPACE) {
                ng_next(ng);
                Token name = ng_expect(ng, TOK_IDENTIFIER);
                int sl = strlen(ng->ns_prefix);
                snprintf(ng->ns_prefix + sl, sizeof(ng->ns_prefix) - sl, "%s.", name.value);
                ASTNode* use_ns = nalloc(NODE_USE_NAMESPACE);
                use_ns->sv = strdup(name.value);
                nadd(prog, use_ns);
                ng_expect(ng, TOK_LBRACE);
                while(ng_peek(ng).type != TOK_RBRACE && ng_peek(ng).type != TOK_EOF) {
                    ASTNode* s = NodeGenerator_parseStmt(ng); if(s) nadd(prog, s);
                }
                ng_expect(ng, TOK_RBRACE);
                ng->ns_prefix[sl] = 0;
            } else if(is_type_name(ng_peek(ng))) {
                Token typetok = ng_next(ng);
                Token aliaz = ng_expect(ng, TOK_IDENTIFIER);
                ng_expect(ng, TOK_SEMICOLON);
                if(typetok.type==TOK_IDENTIFIER && typetok.value) {
                    int si = find_struct_type(typetok.value);
                    if(si>=0) {
                        int newsi = add_struct_type(aliaz.value);
                        struct_types[newsi].fcount = struct_types[si].fcount;
                        struct_types[newsi].size = struct_types[si].size;
                        for(int f=0;f<struct_types[si].fcount;f++) {
                            struct_types[newsi].fields[f] = struct_types[si].fields[f];
                            struct_types[newsi].fields[f].name = strdup(struct_types[si].fields[f].name);
                        }
                    }
                }
            } else if(ng_peek(ng).type==TOK_FN){
                ng_next(ng);
                ASTNode* n = nalloc(NODE_EXTERN_FN_DECL);
                while(ng_peek(ng).type==TOK_STATIC||ng_peek(ng).type==TOK_INLINE||ng_peek(ng).type==TOK_PUB) {
                    if(ng_peek(ng).type==TOK_STATIC){ng_next(ng);n->stc=1;}
                    else if(ng_peek(ng).type==TOK_INLINE){ng_next(ng);n->inl=1;}
                    else if(ng_peek(ng).type==TOK_PUB){ng_next(ng);n->pub=1;}
                }
                Token nm = ng_expect(ng, TOK_IDENTIFIER);
                if(ng->ns_prefix[0]) {
                    char* buf = malloc(strlen(ng->ns_prefix) + strlen(nm.value) + 1);
                    sprintf(buf, "%s%s", ng->ns_prefix, nm.value);
                    n->sv = buf;
                } else n->sv = nm.value;
                nadd(n, NodeGenerator_parseParams(ng));
                ng_expect(ng, TOK_SEMICOLON);
                nadd(prog, n);
            } else { Token _t=ng_peek(ng); error_at(ng->tg->ec, _t.line, _t.col, "expected", "expected fn/namespace/type after extern"); }
        }
        else if(tt==TOK_DEFINE){ nadd(prog, NodeGenerator_parseDefine(ng)); }
        else if(tt==TOK_NAMESPACE) {
            ng_next(ng);
            Token name = ng_expect(ng, TOK_IDENTIFIER);
            int sl = strlen(ng->ns_prefix);
            snprintf(ng->ns_prefix + sl, sizeof(ng->ns_prefix) - sl, "%s.", name.value);
            ASTNode* use_ns = nalloc(NODE_USE_NAMESPACE);
            use_ns->sv = strdup(name.value);
            nadd(prog, use_ns);
            ng_expect(ng, TOK_LBRACE);
            while(ng_peek(ng).type != TOK_RBRACE && ng_peek(ng).type != TOK_EOF) {
                ASTNode* s = NodeGenerator_parseStmt(ng);
                if(s) nadd(prog, s);
            }
            ng_expect(ng, TOK_RBRACE);
            ng->ns_prefix[sl] = 0;
        }
        else if(tt==TOK_USE) {
            ng_next(ng); ng_expect(ng, TOK_NAMESPACE);
            Token name = ng_expect(ng, TOK_IDENTIFIER);
            ng_expect(ng, TOK_SEMICOLON);
            ASTNode* n = nalloc(NODE_USE_NAMESPACE);
            n->sv = strdup(name.value);
            nadd(prog, n);
        }
        else if(tt==TOK_STATIC||tt==TOK_INLINE||tt==TOK_PUB) {
            int stc = (tt==TOK_STATIC);
            int inl = (tt==TOK_INLINE);
            int pub = (tt==TOK_PUB);
            ng_next(ng);
            while(ng_peek(ng).type==TOK_STATIC||ng_peek(ng).type==TOK_INLINE||ng_peek(ng).type==TOK_PUB) {
                if(ng_peek(ng).type==TOK_STATIC) stc=1;
                else if(ng_peek(ng).type==TOK_INLINE) inl=1;
                else pub=1;
                ng_next(ng);
            }
            TokenType next = ng_peek(ng).type;
            if(next==TOK_FN) {
                ng_next(ng);
                ASTNode* n = NodeGenerator_parseFnDef(ng);
                if(stc) n->stc=1;
                if(inl) n->inl=1;
                if(pub) n->pub=1;
                nadd(prog, n);
            } else if(next==TOK_EXTERN) {
                ng_next(ng);
                if(ng_peek(ng).type==TOK_FN){
                    ng_next(ng);
                    ASTNode* n = nalloc(NODE_EXTERN_FN_DECL);
                    while(ng_peek(ng).type==TOK_STATIC||ng_peek(ng).type==TOK_INLINE) {
                        if(ng_peek(ng).type==TOK_STATIC){ng_next(ng);n->stc=1;}
                        else if(ng_peek(ng).type==TOK_INLINE){ng_next(ng);n->inl=1;}
                    }
                    if(stc) n->stc=1;
                    if(inl) n->inl=1;
                    if(pub) n->pub=1;
                    Token nm = ng_expect(ng, TOK_IDENTIFIER);
                    if(ng->ns_prefix[0]) {
                        char* buf = malloc(strlen(ng->ns_prefix) + strlen(nm.value) + 1);
                        sprintf(buf, "%s%s", ng->ns_prefix, nm.value);
                        n->sv = buf;
                    } else n->sv = nm.value;
                    nadd(n, NodeGenerator_parseParams(ng));
                    ng_expect(ng, TOK_SEMICOLON);
                    nadd(prog, n);
                } else if(is_type_name(ng_peek(ng))) {
                    Token typetok = ng_next(ng);
                    Token aliaz = ng_expect(ng, TOK_IDENTIFIER);
                    ng_expect(ng, TOK_SEMICOLON);
                    if(typetok.type==TOK_IDENTIFIER && typetok.value) {
                        int si = find_struct_type(typetok.value);
                        if(si>=0) {
                            int newsi = add_struct_type(aliaz.value);
                            struct_types[newsi].fcount = struct_types[si].fcount;
                            struct_types[newsi].size = struct_types[si].size;
                            for(int f=0;f<struct_types[si].fcount;f++) {
                                struct_types[newsi].fields[f] = struct_types[si].fields[f];
                                struct_types[newsi].fields[f].name = strdup(struct_types[si].fields[f].name);
                            }
                        }
                    }
                } else { Token _t=ng_peek(ng); error_at(ng->tg->ec, _t.line, _t.col, "expected", "expected fn/type after extern"); }
            } else if(next==TOK_TYPEOF) {
                ASTNode* n = NodeGenerator_parseTypeDef(ng);
                nadd(prog, n);
            } else if(inl && next==TOK_IDENTIFIER) {
                Token name_tok = ng_next(ng);
                ng_expect(ng, TOK_LPAREN);
                Token asm_tok = ng_expect(ng, TOK_STRING_LITERAL);
                ASTNode* n = nalloc(NODE_EXTERN_FN_DECL);
                if(ng->ns_prefix[0]) {
                    char* buf = malloc(strlen(ng->ns_prefix) + strlen(name_tok.value) + 1);
                    sprintf(buf, "%s%s", ng->ns_prefix, name_tok.value);
                    n->sv = buf;
                } else n->sv = strdup(name_tok.value);
                n->stc = stc; n->inl = inl; n->pub = pub; n->sv2 = asm_tok.value;
                ASTNode* params = nalloc(NODE_PARAM);
                while(ng_peek(ng).type == TOK_COMMA) { ng_next(ng); nadd(params, parse_one_param(ng)); }
                ng_expect(ng, TOK_RPAREN); ng_expect(ng, TOK_SEMICOLON);
                nadd(n, params); nadd(prog, n);
            } else {
                ASTNode* n = NodeGenerator_parseVarDecl(ng);
                if(stc) n->stc=1;
                if(pub) n->pub=1;
                nadd(prog, n);
            }
        }
        else if(tt==TOK_UNDEFINED||tt==TOK_SHORT||tt==TOK_LONG||tt==TOK_SMALL||
                tt==TOK_INT||tt==TOK_FLOAT||tt==TOK_DOUBLE||tt==TOK_CHAR||
                tt==TOK_BOOL||tt==TOK_NONE)
            { nadd(prog, NodeGenerator_parseVarDecl(ng)); }
        else if(tt==TOK_IDENTIFIER && ng_peek(ng).value && find_struct_type(ng_peek(ng).value)>=0) {
            Token typetok = ng_next(ng);
            if(ng_peek(ng).type == TOK_VAR) {
                ng_next(ng);
                ASTNode* n = nalloc(NODE_VAR_DECL); n->mod = TOK_EOF;
                n->sv2 = strdup(typetok.value);
                Token nm = ng_expect(ng, TOK_IDENTIFIER); n->sv = nm.value;
                if(ng_peek(ng).type==TOK_STAR){n->ptr=1;ng_next(ng);}
                if(ng_peek(ng).type==TOK_LBRACKET){
                    ng_next(ng); Token sz = ng_expect(ng, TOK_INT_LITERAL);
                    n->iv = sz.int_val; ng_expect(ng, TOK_RBRACKET);
                }
                if(ng_peek(ng).type==TOK_EQUALS){ng_next(ng);nadd(n,NodeGenerator_parseExpr(ng));}
                ng_expect(ng, TOK_SEMICOLON);
                nadd(prog, n);
            } else {
                Token aliaz = ng_expect(ng, TOK_IDENTIFIER);
                ng_expect(ng, TOK_SEMICOLON);
                if(typetok.type==TOK_IDENTIFIER && typetok.value) {
                    int si = find_struct_type(typetok.value);
                    if(si>=0) {
                        int newsi = add_struct_type(aliaz.value);
                        struct_types[newsi].fcount = struct_types[si].fcount;
                        struct_types[newsi].size = struct_types[si].size;
                        for(int f=0;f<struct_types[si].fcount;f++) {
                            struct_types[newsi].fields[f] = struct_types[si].fields[f];
                            struct_types[newsi].fields[f].name = strdup(struct_types[si].fields[f].name);
                        }
                    }
                }
            }
        }
        else if(tt==TOK_TYPEOF)
            { nadd(prog, NodeGenerator_parseTypeDef(ng)); }
        else if(tt==TOK_INCDLL) {
            ng_next(ng);
            Token dll = ng_expect(ng, TOK_STRING_LITERAL);
            ng_expect(ng, TOK_SEMICOLON);
            ASTNode* n = nalloc(NODE_INCDLL); n->sv = dll.value; nadd(prog, n);
        } else if(tt==TOK_DLLCALL) {
            ng_next(ng);
            Token fname = ng_expect(ng, TOK_IDENTIFIER);
            ng_expect(ng, TOK_LPAREN);
            ASTNode* n = nalloc(NODE_DLLCALL); n->sv = fname.value; n->line = fname.line; n->col = fname.col;
            if(ng_peek(ng).type != TOK_RPAREN) nadd(n, NodeGenerator_parseExpr(ng));
            while(ng_peek(ng).type == TOK_COMMA) { ng_next(ng); nadd(n, NodeGenerator_parseExpr(ng)); }
            ng_expect(ng, TOK_RPAREN);
            ng_expect(ng, TOK_SEMICOLON);
            nadd(prog, n);
        }
        else {
            Token _t = ng_peek(ng);
            error_at(ng->tg->ec, _t.line, _t.col, "unexpected", "unexpected '%s'", tok_names[tt]);
            ng_next(ng);
            int err_line = _t.line;
            while(ng_peek(ng).type != TOK_EOF && ng_peek(ng).line == err_line) {
                TokenType next = ng_peek(ng).type;
                if(next==TOK_FN||next==TOK_EXTERN||next==TOK_DEFINE||
                   next==TOK_NAMESPACE||next==TOK_USE||
                   next==TOK_STATIC||next==TOK_INLINE||next==TOK_TYPEOF||
                   next==TOK_INCDLL||next==TOK_DLLCALL)
                    break;
                ng_next(ng);
            }
        }
    }
    return prog;
}

// ── CodeGenerator: function-table dispatch ──

#define MAX_PARAMS 8
typedef struct { char* name; int is_static; int is_inline; int func_label; int pcount; TokenType ptypes[MAX_PARAMS]; char* pstypes[MAX_PARAMS]; char* asm_bytes; int parray[MAX_PARAMS]; } FuncInfo;
typedef struct { char* name; int offset; int size; int array_count; int ptr; int usign; TokenType mod; TokenType base_type; int stype_idx; } VarInfo;
typedef struct { char* data; int len; int label; } StrEntry;
typedef struct { char* name; int is_str; long val; char* raw; } GlobalData;

typedef struct { int offset; int label_id; } LabelFixup;
typedef struct { int offset; int data_idx; int is_string; } DataFixup;

#define MAX_DLLS 16
#define MAX_IMPORTS_PER_DLL 128
typedef struct { char* name; char* funcs[MAX_IMPORTS_PER_DLL]; int fcount; } DllImport;
typedef struct { int code_offset; int iat_slot; } DllCallFixup;
DllImport dll_imports[MAX_DLLS]; int dll_import_count; int current_dll_idx;
DllCallFixup dll_fixups[1024]; int dll_fixup_count;
const char* output_format = NULL;
int freestanding = 0;

typedef struct { int off; int fi; } FloatFixup;
typedef struct {
    FILE* out; FuncInfo funcs[MAX_FUNCS]; int fcount;
    VarInfo vars[MAX_VARS]; int vcount, voffset;
    StrEntry strs[MAX_STRINGS]; int scount;
    GlobalData gdata[MAX_GVARS]; int gcount;
    GlobalData defs[MAX_DEFINES]; int dcount;
    char namespaces[64][256]; int nscount;
    int str_counter, label_counter;
    unsigned char* code_buf; int code_len, code_cap;
    int labels[8192]; int label_fixup_count;
    LabelFixup label_fixups[65536];
    DataFixup data_fixups[4096]; int data_fixup_count;
    char cur_func[256];
    int loop_break[32]; int loop_continue[32]; int loop_depth;
    ErrorCtx* ec;
    double fconsts[256]; int fc_count;
    FloatFixup float_fixups[256]; int float_fixup_count;
} CodeGenerator;

void CodeGenerator_init(CodeGenerator* cg, FILE* out, ErrorCtx* ec) {
    cg->out=out; cg->fcount=0; cg->vcount=0; cg->scount=0; cg->gcount=0; cg->dcount=0;
    cg->nscount=0; cg->str_counter=0; cg->label_counter=0; cg->loop_depth=0; cg->ec = ec;
    cg->code_buf = malloc(65536); cg->code_len = 0; cg->code_cap = 65536;
    for(int i=0;i<8192;i++) cg->labels[i] = -1;
    cg->label_fixup_count = 0; cg->data_fixup_count = 0; cg->cur_func[0] = 0;
    cg->fc_count = 0; cg->float_fixup_count = 0;
}

void cg_add_def(CodeGenerator* cg, char* name, int is_str, long val, char* raw) {
    cg->defs[cg->dcount].name = name;
    cg->defs[cg->dcount].is_str = is_str;
    cg->defs[cg->dcount].val = val;
    cg->defs[cg->dcount].raw = raw;
    cg->dcount++;
}

int cg_find_def(CodeGenerator* cg, char* name) {
    for(int i=0;i<cg->dcount;i++) if(!strcmp(cg->defs[i].name,name)) return i;
    return -1;
}

/* HCSF `define` values are full constant expressions, not just the first
 * number in the token text.  The old fallback stopped at the first digit it
 * saw, so `define X8W_REC (X8W_BASE + 0x100)` became 8 (from the "8" in
 * X8W_BASE).  Evaluate the whole expression with the defines seen so far. */
typedef struct { const char* p; CodeGenerator* cg; int depth; } ConstExpr;

static void ce_skip(ConstExpr* e) {
    while(*e->p == ' ' || *e->p == '\t' || *e->p == '\r' || *e->p == '\n') e->p++;
}

static int ce_eat(ConstExpr* e, const char* op) {
    ce_skip(e);
    size_t n = strlen(op);
    if(strncmp(e->p, op, n) == 0) { e->p += n; return 1; }
    return 0;
}

static long ce_parse_expr(ConstExpr* e);

static long ce_parse_primary(ConstExpr* e) {
    ce_skip(e);
    if(*e->p == '(') {
        e->p++;
        long v = ce_parse_expr(e);
        ce_skip(e);
        if(*e->p == ')') e->p++;
        return v;
    }
    if(ce_eat(e, "-")) return -ce_parse_primary(e);
    if(ce_eat(e, "+")) return ce_parse_primary(e);
    if(ce_eat(e, "~")) return ~ce_parse_primary(e);
    if(isdigit((unsigned char)*e->p)) {
        char* end = NULL;
        long v = strtol(e->p, &end, 0);
        if(end && end != e->p) { e->p = end; return v; }
        e->p++;
        return 0;
    }
    if(isalpha((unsigned char)*e->p) || *e->p == '_') {
        const char* start = e->p;
        while(isalnum((unsigned char)*e->p) || *e->p == '_') e->p++;
        size_t len = (size_t)(e->p - start);
        char name[256];
        if(len >= sizeof(name)) len = sizeof(name) - 1;
        memcpy(name, start, len);
        name[len] = 0;
        int di = cg_find_def(e->cg, name);
        if(di >= 0 && !e->cg->defs[di].is_str) return e->cg->defs[di].val;
        return 0;
    }
    if(*e->p) e->p++;
    return 0;
}

static long ce_parse_mul(ConstExpr* e) {
    long v = ce_parse_primary(e);
    while(1) {
        if(ce_eat(e, "*")) v *= ce_parse_primary(e);
        else if(ce_eat(e, "/")) { long d = ce_parse_primary(e); v = d ? v / d : 0; }
        else if(ce_eat(e, "%")) { long d = ce_parse_primary(e); v = d ? v % d : 0; }
        else break;
    }
    return v;
}

static long ce_parse_add(ConstExpr* e) {
    long v = ce_parse_mul(e);
    while(1) {
        if(ce_eat(e, "+")) v += ce_parse_mul(e);
        else if(ce_eat(e, "-")) v -= ce_parse_mul(e);
        else break;
    }
    return v;
}

static long ce_parse_shift(ConstExpr* e) {
    long v = ce_parse_add(e);
    while(1) {
        if(ce_eat(e, "<<")) v <<= ce_parse_add(e);
        else if(ce_eat(e, ">>")) v >>= ce_parse_add(e);
        else break;
    }
    return v;
}

static long ce_parse_bitand(ConstExpr* e) {
    long v = ce_parse_shift(e);
    while(ce_eat(e, "&")) v &= ce_parse_shift(e);
    return v;
}

static long ce_parse_bitxor(ConstExpr* e) {
    long v = ce_parse_bitand(e);
    while(ce_eat(e, "^")) v ^= ce_parse_bitand(e);
    return v;
}

static long ce_parse_bitor(ConstExpr* e) {
    long v = ce_parse_bitxor(e);
    while(ce_eat(e, "|")) v |= ce_parse_bitxor(e);
    return v;
}

static long ce_parse_expr(ConstExpr* e) {
    return ce_parse_bitor(e);
}

static long eval_define_expr(const char* raw, CodeGenerator* cg) {
    ConstExpr e = { raw, cg, 0 };
    return ce_parse_expr(&e);
}

void cg_add_global(CodeGenerator* cg, char* name, int is_str, long val) {
    cg->gdata[cg->gcount].name = name;
    cg->gdata[cg->gcount].is_str = is_str;
    cg->gdata[cg->gcount].val = val;
    cg->gcount++;
}

int cg_find_global(CodeGenerator* cg, char* name) {
    for(int i=0;i<cg->gcount;i++) if(!strcmp(cg->gdata[i].name,name)) return i;
    return -1;
}

int cg_add_func(CodeGenerator* cg, char* name, int stc, int inl) {
    for(int i=0;i<cg->fcount;i++) if(!strcmp(cg->funcs[i].name,name)) return i;
    cg->funcs[cg->fcount].name=name; cg->funcs[cg->fcount].is_static=stc; cg->funcs[cg->fcount].is_inline=inl; cg->funcs[cg->fcount].func_label=-1;
    cg->funcs[cg->fcount].pcount=0; cg->funcs[cg->fcount].asm_bytes=0;
    return cg->fcount++;
}

void cg_set_func_params(CodeGenerator* cg, int fi, ASTNode* params_node) {
    if(fi<0||fi>=cg->fcount) return;
    FuncInfo* f = &cg->funcs[fi];
    f->pcount = params_node->cc;
    for(int i=0;i<f->pcount&&i<MAX_PARAMS;i++) {
        f->ptypes[i] = params_node->c[i]->ts;
        f->pstypes[i] = params_node->c[i]->sv2;
        f->parray[i] = params_node->c[i]->ptr;
    }
}

int find_func_ns(CodeGenerator* cg, char* name, char** out_name) {
    for(int i=0;i<cg->fcount;i++) if(!strcmp(cg->funcs[i].name,name)) { if(out_name) *out_name = cg->funcs[i].name; return i; }
    for(int n=0;n<cg->nscount;n++) {
        char buf[512];
        snprintf(buf, sizeof(buf), "%s.%s", cg->namespaces[n], name);
        for(int i=0;i<cg->fcount;i++) if(!strcmp(cg->funcs[i].name,buf)) { if(out_name) *out_name = cg->funcs[i].name; return i; }
    }
    return -1;
}

int cg_get_str(CodeGenerator* cg, char* data) {
    for(int i=0;i<cg->scount;i++) if(!strcmp(cg->strs[i].data,data)) return i;
    cg->strs[cg->scount].data=strdup(data);
    cg->strs[cg->scount].len=strlen(data);
    cg->strs[cg->scount].label=cg->str_counter++;
    return cg->scount++;
}

int cg_add_var(CodeGenerator* cg, char* name, TokenType mod, TokenType base_type, int array_count, int stype_idx, int ptr, int usign) {
    int size = 8;
    if(stype_idx >= 0) size = struct_types[stype_idx].size;
    else if(mod==TOK_SHORT) size = 2;
    else if(mod==TOK_SMALL) size = 1;
    int total = stype_idx >= 0 ? size : (size * (array_count > 0 ? array_count : 1));
    cg->voffset -= total; int idx=cg->vcount;
    cg->vars[idx].name=name; cg->vars[idx].offset=cg->voffset; cg->vars[idx].size=size;
    cg->vars[idx].array_count=array_count; cg->vars[idx].ptr=ptr; cg->vars[idx].usign=usign; cg->vars[idx].mod=mod; cg->vars[idx].base_type=base_type; cg->vars[idx].stype_idx=stype_idx;
    cg->vcount++; return idx;
}

int cg_find_var(CodeGenerator* cg, char* name) {
    for(int i=0;i<cg->vcount;i++) if(!strcmp(cg->vars[i].name,name)) return i;
    return -1;
}

// ── Byte emission ──
static void e1(CodeGenerator* cg, unsigned char b) {
    if(cg->code_len >= cg->code_cap) {
        cg->code_cap *= 2;
        cg->code_buf = realloc(cg->code_buf, cg->code_cap);
    }
    cg->code_buf[cg->code_len++] = b;
}
static void e4(CodeGenerator* cg, unsigned int v) {
    e1(cg, v&0xFF); e1(cg, (v>>8)&0xFF); e1(cg, (v>>16)&0xFF); e1(cg, (v>>24)&0xFF);
}
static void e8(CodeGenerator* cg, unsigned long long v) {
    e4(cg, (unsigned)(v&0xFFFFFFFF)); e4(cg, (unsigned)((v>>32)&0xFFFFFFFF));
}

// ── Label / fixup system ──
static void def_label(CodeGenerator* cg, int id)    { cg->labels[id] = cg->code_len; }
static void fixup_label(CodeGenerator* cg, int id)  { cg->label_fixups[cg->label_fixup_count].offset = cg->code_len; cg->label_fixups[cg->label_fixup_count].label_id = id; cg->label_fixup_count++; e4(cg, 0); }
static void fixup_data(CodeGenerator* cg, int data_idx, int is_str) { cg->data_fixups[cg->data_fixup_count].offset = cg->code_len; cg->data_fixups[cg->data_fixup_count].data_idx = data_idx; cg->data_fixups[cg->data_fixup_count].is_string = is_str; cg->data_fixup_count++; e4(cg, 0); }

void cg_emit_data(CodeGenerator* cg) {
    int data_base = cg->code_len;
    int global_offsets[256], str_offsets[256];
    int cur = 0;
    for(int i=0;i<cg->gcount;i++) { global_offsets[i] = cur; cur += 8; }
    for(int i=0;i<cg->scount;i++) { str_offsets[i] = cur; cur += cg->strs[i].len + 1; }
    for(int i=0;i<cg->data_fixup_count;i++) {
        int off = cg->data_fixups[i].offset;
        int target = data_base + (cg->data_fixups[i].is_string ? str_offsets[cg->data_fixups[i].data_idx] : global_offsets[cg->data_fixups[i].data_idx]);
        int disp = target - (off + 4);
        cg->code_buf[off] = disp&0xFF; cg->code_buf[off+1] = (disp>>8)&0xFF;
        cg->code_buf[off+2] = (disp>>16)&0xFF; cg->code_buf[off+3] = (disp>>24)&0xFF;
    }
    for(int i=0;i<cg->label_fixup_count;i++) {
        int off = cg->label_fixups[i].offset;
        int target = cg->labels[cg->label_fixups[i].label_id];
        int disp = target - (off + 4);
        cg->code_buf[off] = disp&0xFF; cg->code_buf[off+1] = (disp>>8)&0xFF;
        cg->code_buf[off+2] = (disp>>16)&0xFF; cg->code_buf[off+3] = (disp>>24)&0xFF;
    }
    for(int i=0;i<cg->gcount;i++) {
        unsigned long long v = cg->gdata[i].is_str ? (unsigned long long)data_base + str_offsets[cg->gdata[i].val] : (unsigned long long)cg->gdata[i].val;
        e8(cg, v);
    }
    for(int i=0;i<cg->scount;i++) {
        for(int j=0;j<cg->strs[i].len;j++) e1(cg, cg->strs[i].data[j]);
        e1(cg, 0);
    }
    // emit float constants
    int float_data_start = cg->code_len;
    for(int i=0;i<cg->fc_count;i++) {
        double d = cg->fconsts[i]; unsigned long long bits;
        memcpy(&bits, &d, 8); e8(cg, bits);
    }
    // resolve float fixups (movsd xmm0, [rip+disp] at offset)
    for(int i=0;i<cg->float_fixup_count;i++) {
        int off = cg->float_fixups[i].off;
        int target = float_data_start + cg->float_fixups[i].fi * 8;
        int disp = target - (off + 8);
        cg->code_buf[off+4] = disp&0xFF; cg->code_buf[off+5] = (disp>>8)&0xFF;
        cg->code_buf[off+6] = (disp>>16)&0xFF; cg->code_buf[off+7] = (disp>>24)&0xFF;
    }
}

// ── x86-64 instruction encoder helpers ──

static void emm(CodeGenerator* cg, int mod, int reg, int rm) {
    e1(cg, (mod<<6) | ((reg&7)<<3) | (rm&7));
}
static void esib(CodeGenerator* cg, int sc, int idx, int base) {
    e1(cg, (sc<<6) | ((idx&7)<<3) | (base&7));
}

static void emov_rax_i64(CodeGenerator* cg, unsigned long long v) { e1(cg,0x48);e1(cg,0xB8);e8(cg,v); }
static void emov_rax_rbp(CodeGenerator* cg, int disp, int sz, int uns) {
    if(sz==1) { e1(cg,0x48);e1(cg,0x0F);e1(cg,uns?0xB6:0xBE);emm(cg,2,0,5);e4(cg,disp); }
    else if(sz==2) { e1(cg,0x48);e1(cg,0x0F);e1(cg,uns?0xB7:0xBF);emm(cg,2,0,5);e4(cg,disp); }
    else { e1(cg,0x48);e1(cg,0x8B);emm(cg,2,0,5);e4(cg,disp); }
}
static void emov_rbp_rax(CodeGenerator* cg, int disp, int sz) {
    if(sz==1) { e1(cg,0x88);emm(cg,2,0,5);e4(cg,disp); }
    else if(sz==2) { e1(cg,0x66);e1(cg,0x89);emm(cg,2,0,5);e4(cg,disp); }
    else { e1(cg,0x48);e1(cg,0x89);emm(cg,2,0,5);e4(cg,disp); }
}
static void emov_rbp_reg(CodeGenerator* cg, int disp, int sz, int reg) {
    if(sz==1) {
        int need_rex = (reg >= 4);
        if(need_rex) e1(cg, 0x40 | ((reg & 8) ? 4 : 0));
        e1(cg, 0x88);
        emm(cg, 2, reg & 7, 5);
        e4(cg, disp);
    } else if(sz==2) {
        e1(cg, 0x66);
        if(reg & 8) e1(cg, 0x44);
        e1(cg, 0x89);
        emm(cg, 2, reg & 7, 5);
        e4(cg, disp);
    } else {
        int rex = 0x48 | ((reg & 8) ? 4 : 0);
        e1(cg, rex);
        e1(cg, 0x89);
        emm(cg, 2, reg & 7, 5);
        e4(cg, disp);
    }
}
static void emov_rsp_rax(CodeGenerator* cg, int off) {
    if(off < -128 || off > 127) { e1(cg,0x48);e1(cg,0x89);e1(cg,0x84);e1(cg,0x24);e4(cg,off); }
    else { e1(cg,0x48);e1(cg,0x89);e1(cg,0x44);e1(cg,0x24);e1(cg,off&0xFF); }
}
static void emov_rax_rsp0(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0x89);e1(cg,0xE0); }
// SSE helpers
static void emovq_rax_xmm0(CodeGenerator* cg) { e1(cg,0x66);e1(cg,0x48);e1(cg,0x0F);e1(cg,0x7E);emm(cg,3,0,0); }
static void emovq_xmm0_rcx(CodeGenerator* cg) { e1(cg,0x66);e1(cg,0x48);e1(cg,0x0F);e1(cg,0x6E);emm(cg,3,0,1); }
static void emovq_xmm1_rax(CodeGenerator* cg) { e1(cg,0x66);e1(cg,0x48);e1(cg,0x0F);e1(cg,0x6E);emm(cg,3,1,0); }
static void emovsd_xmm0_rip(CodeGenerator* cg) { e1(cg,0xF2);e1(cg,0x0F);e1(cg,0x10);e1(cg,0x05);e4(cg,0); }
static void eaddsd(CodeGenerator* cg) { e1(cg,0xF2);e1(cg,0x0F);e1(cg,0x58);emm(cg,3,0,1); }
static void esubsd(CodeGenerator* cg) { e1(cg,0xF2);e1(cg,0x0F);e1(cg,0x5C);emm(cg,3,0,1); }
static void emulsd(CodeGenerator* cg) { e1(cg,0xF2);e1(cg,0x0F);e1(cg,0x59);emm(cg,3,0,1); }
static void edivsd(CodeGenerator* cg) { e1(cg,0xF2);e1(cg,0x0F);e1(cg,0x5E);emm(cg,3,0,1); }
static void eucomisd(CodeGenerator* cg) { e1(cg,0x66);e1(cg,0x0F);e1(cg,0x2E);emm(cg,3,0,1); }
static void exor_rax_rax(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0x31);emm(cg,3,0,0); }
static void eand_rax_rcx(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0x21);e1(cg,0xC8); }
static void enot_rax(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0xF7);e1(cg,0xD0); }
static void eadd_rax_rcx(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0x01);emm(cg,3,1,0); }
static void esub_rcx_rax(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0x29);emm(cg,3,0,1); }
static void eimul_rax_rcx(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0x0F);e1(cg,0xAF);e1(cg,0xC1); }
static void ecqo(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0x99); }
static void eidiv_rcx(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0xF7);emm(cg,3,7,1); }
static void ediv_rcx(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0xF7);emm(cg,3,6,1); }
static void exor_rax_rcx(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0x31);e1(cg,0xC8); }
static void ecmp_rax_0(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0x83);e1(cg,0xF8);e1(cg,0); }
static void ecmp_rcx_rax(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0x39);e1(cg,0xC1); }
static void esetcc_al(CodeGenerator* cg, int cc) { e1(cg,0x0F);e1(cg,0x90|(cc&0xF));e1(cg,0xC0); }
static void emovzx_rax_al(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0x0F);e1(cg,0xB6);emm(cg,3,0,0); }
static void emov_rax_rdx(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0x89);e1(cg,0xD0); }
static void emov_rcx_rax(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0x89);emm(cg,3,0,1); }
static void eor_rax_rcx(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0x09);emm(cg,3,1,0); }
static void eshr_rax_cl(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0xD3);e1(cg,0xE8); }
static void eshl_rax_cl(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0xD3);e1(cg,0xE0); }
static void emov_rdi_rax(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0x89);emm(cg,3,0,7); }
static void emov_rdi_i64(CodeGenerator* cg, unsigned long long v) { e1(cg,0x48);e1(cg,0xBF);e8(cg,v); }
static void emov_rsi_rax(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0x89);emm(cg,3,0,6); }
static void emov_rdx_rcx(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0x89);emm(cg,3,1,2); }
static void emov_rax_rip(CodeGenerator* cg, int gi) { e1(cg,0x48);e1(cg,0x8B);emm(cg,0,0,5);fixup_data(cg,gi,0); }
static void elea_rax_rip(CodeGenerator* cg, int si) { e1(cg,0x48);e1(cg,0x8D);emm(cg,0,0,5);fixup_data(cg,si,1); }
static void elea_rax_rbp(CodeGenerator* cg, int disp) { e1(cg,0x48);e1(cg,0x8D);emm(cg,2,0,5);e4(cg,disp); }
static void emov_rax_rcx(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0x8B);emm(cg,3,0,1); }
static void emov_reg_rax(CodeGenerator* cg, int reg) {
    int rex = 0x48 | ((reg&8)?1:0);
    e1(cg,rex);e1(cg,0x89);emm(cg,3,0,reg&7);
}
static void emov_rdi_rsi(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0x89);emm(cg,3,6,7); }
static void emov_rcx_i32(CodeGenerator* cg, int v) { e1(cg,0x48);e1(cg,0xC7);e1(cg,0xC1);e4(cg,v); }
static void emov_rdi_i32(CodeGenerator* cg, int v) { e1(cg,0x48);e1(cg,0xC7);e1(cg,0xC7);e4(cg,v); }
static void emov_rax_i32(CodeGenerator* cg, int v) { e1(cg,0x48);e1(cg,0xC7);e1(cg,0xC0);e4(cg,v); }
static void epush_rbp(CodeGenerator* cg) { e1(cg,0x55); }
static void epush_rax(CodeGenerator* cg) { e1(cg,0x50); }
static void epop_rcx(CodeGenerator* cg)  { e1(cg,0x59); }
static void epush_rcx(CodeGenerator* cg) { e1(cg,0x51); }
static void epop_rax(CodeGenerator* cg)  { e1(cg,0x58); }
/* Pop into a SysV register number (RAX=0, RDI=7, R8=8, R9=9). */
static void epop_reg(CodeGenerator* cg, int reg) {
    if(reg == 0) { epop_rax(cg); return; }
    if(reg >= 8) { e1(cg,0x41); e1(cg,0x58 + (reg & 7)); return; }
    e1(cg,0x58 + reg);
}
static void estore_rax_rip(CodeGenerator* cg, int gi) { e1(cg,0x48);e1(cg,0x89);emm(cg,0,0,5);fixup_data(cg,gi,0); }
static void epop_rbp(CodeGenerator* cg)  { e1(cg,0x5D); }
static void emov_rbp_rsp(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0x89);e1(cg,0xE5); }
static void emov_rsp_rbp(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0x89);e1(cg,0xEC); }
static void esub_rsp_i32(CodeGenerator* cg, int v) { e1(cg,0x48);e1(cg,0x81);e1(cg,0xEC);e4(cg,v); }
static void eadd_rsp_i32(CodeGenerator* cg, int v) { e1(cg,0x48);e1(cg,0x81);e1(cg,0xC4);e4(cg,v); }
static void eret(CodeGenerator* cg) { e1(cg,0xC3); }
static void esyscall(CodeGenerator* cg) { e1(cg,0x0F);e1(cg,0x05); }
static void erepne_scasb(CodeGenerator* cg) { e1(cg,0xF2);e1(cg,0xAE); }
static void enot_rcx(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0xF7);e1(cg,0xD1); }
static void edec_rcx(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0xFF);e1(cg,0xC9); }
static void eadd_rax_i32(CodeGenerator* cg, int v) { e1(cg,0x48);e1(cg,0x05);e4(cg,v); }
static void esub_rax_i32(CodeGenerator* cg, int v) { e1(cg,0x48);e1(cg,0x2D);e4(cg,v); }
static void ecall(CodeGenerator* cg, int lbl) { e1(cg,0xE8);fixup_label(cg, lbl); }
static void eje(CodeGenerator* cg, int lbl)  { e1(cg,0x0F);e1(cg,0x84);fixup_label(cg, lbl); }
static void ejne(CodeGenerator* cg, int lbl) { e1(cg,0x0F);e1(cg,0x85);fixup_label(cg, lbl); }
static void ejmp(CodeGenerator* cg, int lbl) { e1(cg,0xE9);fixup_label(cg, lbl); }

// Load from [rdi + rcx*scale] into RAX, zero/sign-extend based on sz
static void eload_rdi_rcx(CodeGenerator* cg, int sc, int sz, int uns) {
    if(sz==1) { e1(cg,0x48);e1(cg,0x0F);e1(cg,uns?0xB6:0xBE);e1(cg,0x04);esib(cg,sc,1,7); }
    else if(sz==2) { e1(cg,0x48);e1(cg,0x0F);e1(cg,uns?0xB7:0xBF);e1(cg,0x04);esib(cg,sc,1,7); }
    else { e1(cg,0x48);e1(cg,0x8B);e1(cg,0x04);esib(cg,sc,1,7); }
}
// Store low sz bytes of RAX to [rdi + rcx*scale]
static void estore_rdi_rcx(CodeGenerator* cg, int sc, int sz) {
    if(sz==1) { e1(cg,0x88);e1(cg,0x04);esib(cg,sc,1,7); }
    else if(sz==2) { e1(cg,0x66);e1(cg,0x89);e1(cg,0x04);esib(cg,sc,1,7); }
    else { e1(cg,0x48);e1(cg,0x89);e1(cg,0x04);esib(cg,sc,1,7); }
}
// Array access helpers: [rbp+off + rcx*scale] with disp32
static void eload_array(CodeGenerator* cg, int off, int sz) {
    if(sz==1) { e1(cg,0x48);e1(cg,0x0F);e1(cg,0xBE);e1(cg,0x84);esib(cg,0,1,5);e4(cg,off); }
    else if(sz==2) { e1(cg,0x48);e1(cg,0x0F);e1(cg,0xBF);e1(cg,0x84);esib(cg,1,1,5);e4(cg,off); }
    else { e1(cg,0x48);e1(cg,0x8B);e1(cg,0x84);esib(cg,3,1,5);e4(cg,off); }
}
static void estore_array(CodeGenerator* cg, int off, int sz) {
    if(sz==1) { e1(cg,0x88);e1(cg,0x84);esib(cg,0,1,5);e4(cg,off); }
    else if(sz==2) { e1(cg,0x66);e1(cg,0x89);e1(cg,0x84);esib(cg,1,1,5);e4(cg,off); }
    else { e1(cg,0x48);e1(cg,0x89);e1(cg,0x84);esib(cg,3,1,5);e4(cg,off); }
}

// ── Helpers for itoa / printf format expansion ──
static void exor_rdx_rdx(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0x31);e1(cg,0xD2); }
static void eneg_rax(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0xF7);e1(cg,0xD8); }
static void emov_rbx_i32(CodeGenerator* cg, int v) { e1(cg,0x48);e1(cg,0xC7);e1(cg,0xC3);e4(cg,v); }
static void ediv_rbx(CodeGenerator* cg) { e1(cg,0x48);e1(cg,0xF7);e1(cg,0xF3); }
static void ejns(CodeGenerator* cg, int lbl) { e1(cg,0x0F);e1(cg,0x89);fixup_label(cg, lbl); }
static void esub_rsp_imm8(CodeGenerator* cg, int v) { e1(cg,0x48);e1(cg,0x83);e1(cg,0xEC);e1(cg,v); }
static void eadd_rsp_imm8(CodeGenerator* cg, int v) { e1(cg,0x48);e1(cg,0x83);e1(cg,0xC4);e1(cg,v); }

// emit write syscall for [rsp+rcx], length in RDX, preserves RCX
static void emit_write_rsp_rcx(CodeGenerator* cg) {
    e1(cg,0x48);e1(cg,0x8D);e1(cg,0x34);e1(cg,0x0C);  // lea rsi, [rsp+rcx]
    emov_rdi_i32(cg, 1);
    emov_rax_i32(cg, 1);
    esyscall(cg);
}

// Emit inline itoa: convert RAX to decimal string and write to stdout
static void etest_r8_r8(CodeGenerator* cg) { e1(cg,0x4D);e1(cg,0x85);e1(cg,0xC0); }
static void emov_r8_i32(CodeGenerator* cg, int v) { e1(cg,0x49);e1(cg,0xC7);e1(cg,0xC0);e4(cg,v); }
static void emit_itoa_write(CodeGenerator* cg) {
    int L_not_zero = cg->label_counter++;
    int L_pos = cg->label_counter++;
    int L_loop = cg->label_counter++;
    int L_after_neg = cg->label_counter++;
    int L_end = cg->label_counter++;

    esub_rsp_imm8(cg, 24);
    emov_rcx_i32(cg, 24);

    ecmp_rax_0(cg);
    ejne(cg, L_not_zero);
    // zero: store '0', write 1 byte
    edec_rcx(cg);
    e1(cg,0xC6);e1(cg,0x04);e1(cg,0x0C);e1(cg,0x30);  // mov byte [rsp+rcx], '0'
    e1(cg,0xBA);e1(cg,0x01);e1(cg,0x00);e1(cg,0x00);e1(cg,0x00);  // mov edx, 1
    emit_write_rsp_rcx(cg);
    eadd_rsp_imm8(cg, 24);
    ejmp(cg, L_end);
    def_label(cg, L_not_zero);

    emov_r8_i32(cg, 0);
    ejns(cg, L_pos);
    emov_r8_i32(cg, 1);
    eneg_rax(cg);
    def_label(cg, L_pos);

    emov_rbx_i32(cg, 10);
    def_label(cg, L_loop);
    edec_rcx(cg);
    exor_rdx_rdx(cg);
    ediv_rbx(cg);
    e1(cg,0x80);e1(cg,0xC2);e1(cg,0x30);  // add dl, '0'
    e1(cg,0x88);e1(cg,0x14);e1(cg,0x0C);  // mov [rsp+rcx], dl
    ecmp_rax_0(cg);
    ejne(cg, L_loop);

    etest_r8_r8(cg);
    eje(cg, L_after_neg);
    edec_rcx(cg);
    e1(cg,0xC6);e1(cg,0x04);e1(cg,0x0C);e1(cg,0x2D);  // mov byte [rsp+rcx], '-'
    def_label(cg, L_after_neg);

    // write: rdx = 24 - rcx, rsi = rsp + rcx
    emov_rbx_i32(cg, 24);
    e1(cg,0x48);e1(cg,0x29);e1(cg,0xCB);  // sub rbx, rcx  (rbx = 24 - rcx)
    e1(cg,0x48);e1(cg,0x89);e1(cg,0xDA);  // mov rdx, rbx
    emit_write_rsp_rcx(cg);
    eadd_rsp_imm8(cg, 24);
    def_label(cg, L_end);
}

static int cg_add_float(CodeGenerator* cg, double d);
// ── ELF64 / BIN writers ──
static void write_elf(const char* path, unsigned char* buf, int len, int start_off) {
    int pagesz = 4096;
    int total_file = 120 + len;
    int memsz = ((total_file + pagesz - 1) / pagesz) * pagesz;
    unsigned long long base = 0x400000;
    unsigned long long entry = base + 120 + start_off;

    unsigned char elf[64] = {
        0x7F,'E','L','F', 2, 1, 1, 0, 0,0,0,0,0,0,0,0,
        2, 0, 0x3E, 0, 1,0,0,0,
        0,0,0,0,0,0,0,0, // e_entry
        64,0,0,0,0,0,0,0, // e_phoff
        0,0,0,0,0,0,0,0, // e_shoff
        0,0,0,0, 64,0, 56,0, 1,0, 0,0, 0,0, 0,0
    };
    for(int i=0;i<8;i++) elf[24+i] = (entry>>(i*8))&0xFF;

    unsigned char phdr[56] = {0};
    phdr[0] = 1; phdr[4] = 7; phdr[5] = 0; phdr[6] = 0; phdr[7] = 0;
    for(int i=0;i<8;i++) { phdr[8+i]  = (0ull>>(i*8))&0xFF; }
    for(int i=0;i<8;i++) { phdr[16+i] = (base>>(i*8))&0xFF; }
    for(int i=0;i<8;i++) { phdr[24+i] = (base>>(i*8))&0xFF; }
    for(int i=0;i<8;i++) { phdr[32+i] = ((unsigned long long)total_file>>(i*8))&0xFF; }
    for(int i=0;i<8;i++) { phdr[40+i] = ((unsigned long long)memsz>>(i*8))&0xFF; }
    for(int i=0;i<8;i++) { phdr[48+i] = ((unsigned long long)pagesz>>(i*8))&0xFF; }

    FILE* f = fopen(path, "wb");
    if(!f) { perror("write_elf"); return; }
    fwrite(elf, 1, 64, f);
    fwrite(phdr, 1, 56, f);
    fwrite(buf, 1, len, f);
    if(memsz > total_file) {
        unsigned char pad[4096] = {0};
        fwrite(pad, 1, memsz - total_file, f);
    }
    fclose(f);
}

static void write_bin(const char* path, unsigned char* buf, int len, unsigned long long origin) {
    (void)origin;
    FILE* f = fopen(path, "wb");
    if(!f) { perror("write_bin"); return; }
    fwrite(buf, 1, len, f);
    fclose(f);
}

/* Woodpile XEC1: 28-byte header followed by flat raw x86-64 code/data.
 * The loader maps the image at load_addr and calls load_addr + entry with
 * xec_args_t* in RDI.  HCSF code is position-independent (all fixups are
 * RIP-relative), so no relocations are needed. */
static void put32(unsigned char* p, unsigned int v) {
    p[0] = v & 0xFF; p[1] = (v >> 8) & 0xFF;
    p[2] = (v >> 16) & 0xFF; p[3] = (v >> 24) & 0xFF;
}

static void write_xec(const char* path, unsigned char* buf, int len,
                      int start_off, unsigned long long load_addr) {
    /* struct.Struct("<IHHIIIII"): magic, ver, flags, entry, code, data,
     * bss, load.  Four bytes + two u16 + five u32 = 28 bytes. */
    unsigned char hdr[28] = {0};
    put32(hdr + 0, 0x31434558);  /* "XEC1" */
    put32(hdr + 4, 1 | (0 << 16)); /* version=1, flags=0 */
    put32(hdr + 8, (unsigned int)start_off);  /* entry offset */
    put32(hdr + 12, (unsigned int)len);       /* code_size */
    put32(hdr + 16, 0);                       /* data_size */
    put32(hdr + 20, 0);                       /* bss_size */
    put32(hdr + 24, (unsigned int)load_addr); /* load_addr */

    FILE* f = fopen(path, "wb");
    if(!f) { perror("write_xec"); return; }
    fwrite(hdr, 1, sizeof(hdr), f);
    fwrite(buf, 1, len, f);
    fclose(f);
}

static void write_pe(const char* path, unsigned char* code, int code_len, int start_off, int is_pe32plus) {
    int fa = 0x200, sa = 0x1000;
    int es = is_pe32plus ? 8 : 4;
    unsigned long long ib = is_pe32plus ? 0x140000000ULL : 0x400000ULL;

    int iid_sz = (dll_import_count + 1) * 20;
    int int_sz = 0, iat_sz = 0;
    for(int d=0;d<dll_import_count;d++) {
        int cnt = dll_imports[d].fcount;
        int_sz += (cnt + 1) * es;
        iat_sz += (cnt + 1) * es;
    }
    int hn_sz = 0;
    for(int d=0;d<dll_import_count;d++) for(int f=0;f<dll_imports[d].fcount;f++) {
        int nl = strlen(dll_imports[d].funcs[f]);
        hn_sz += 2 + nl + 1;
        if(hn_sz % 2) hn_sz++;
    }
    int dn_sz = 0;
    for(int d=0;d<dll_import_count;d++) dn_sz += strlen(dll_imports[d].name) + 1;

    int idata_sz = iid_sz + int_sz + iat_sz + hn_sz + dn_sz;
    int oh_fixed_sz = is_pe32plus ? 112 : 96;
    int oh_sz = oh_fixed_sz + 16 * 8;
    int hdr_sz = 0x80 + 4 + 20 + oh_sz + 2 * 40;
    int hdr_off = ((hdr_sz + fa - 1) / fa) * fa;

    int text_rva = sa;
    int text_off = hdr_off;
    int text_fsz = code_len;
    int text_vsz = ((code_len + sa - 1) / sa) * sa;

    int idata_rva = text_rva + text_vsz;
    int idata_off = text_off + ((code_len + fa - 1) / fa) * fa;
    int idata_vsz = ((idata_sz + sa - 1) / sa) * sa;

    // patch DLL call fixups
    for(int i=0;i<dll_fixup_count;i++) {
        int slot = dll_fixups[i].iat_slot;
        int iat_off_in_idata = iid_sz + int_sz;
        int iat_rva_entry = idata_rva + iat_off_in_idata + slot * es;
        int rip = text_rva + dll_fixups[i].code_offset + 6;
        int disp = iat_rva_entry - rip;
        unsigned char* p = code + dll_fixups[i].code_offset + 2;
        p[0] = disp & 0xFF; p[1] = (disp>>8)&0xFF;
        p[2] = (disp>>16)&0xFF; p[3] = (disp>>24)&0xFF;
    }

    // build .idata buffer
    unsigned char* idata = calloc(idata_sz, 1);
    int ip = 0;
    // IID array
    int int_off = iid_sz;
    int iat_off = iid_sz + int_sz;
    int hn_off = iid_sz + int_sz + iat_sz;
    int dn_off = iid_sz + int_sz + iat_sz + hn_sz;
    int hint_name_cur = hn_off;
    int dll_name_cur = dn_off;
    for(int d=0;d<dll_import_count;d++) {
        int iid_entry_offset = ip;
        ip += 4; // OriginalFirstThunk (placeholder, filled below)
        idata[ip++] = 0; idata[ip++] = 0; idata[ip++] = 0; idata[ip++] = 0; // TimeDateStamp
        idata[ip++] = 0; idata[ip++] = 0; idata[ip++] = 0; idata[ip++] = 0; // ForwarderChain
        ip += 4; // Name (placeholder, filled below)
        ip += 4; // FirstThunk (placeholder, filled below)

        int int_rva_for_this_dll = idata_rva + int_off;
        int iat_rva_for_this_dll = idata_rva + iat_off;
        int dn_rva = idata_rva + dll_name_cur;

        unsigned char* p = idata + iid_entry_offset;
        for(int b=0;b<4;b++) p[b] = (int_rva_for_this_dll >> (b*8)) & 0xFF;
        p = idata + iid_entry_offset + 12;
        for(int b=0;b<4;b++) p[b] = (dn_rva >> (b*8)) & 0xFF;
        p = idata + iid_entry_offset + 16;
        for(int b=0;b<4;b++) p[b] = (iat_rva_for_this_dll >> (b*8)) & 0xFF;

        // write INT entries for this DLL
        for(int f=0;f<dll_imports[d].fcount;f++) {
            int hn_rva = idata_rva + hint_name_cur;
            unsigned char* pe = idata + int_off;
            for(int b=0;b<es;b++) pe[b] = (hn_rva >> (b*8)) & 0xFF;
            int_off += es;
            // IAT entry (same value)
            pe = idata + iat_off;
            for(int b=0;b<es;b++) pe[b] = (hn_rva >> (b*8)) & 0xFF;
            iat_off += es;
            // hint/name entry
            int nl = strlen(dll_imports[d].funcs[f]);
            idata[hint_name_cur] = 0; idata[hint_name_cur+1] = 0; // hint = 0
            memcpy(idata + hint_name_cur + 2, dll_imports[d].funcs[f], nl);
            hint_name_cur += 2 + nl + 1;
            if(hint_name_cur % 2) hint_name_cur++;
        }
        // zero terminator for INT and IAT
        int_off += es; iat_off += es;
        // DLL name string
        int dl = strlen(dll_imports[d].name);
        memcpy(idata + dll_name_cur, dll_imports[d].name, dl);
        idata[dll_name_cur + dl] = 0;
        dll_name_cur += dl + 1;
    }
    // zero terminator IID
    memset(idata + ip, 0, 20); ip += 20;

    FILE* f = fopen(path, "wb");
    if(!f) { perror("write_pe"); free(idata); return; }

    // DOS header
    unsigned char dos[0x80] = {0};
    dos[0] = 'M'; dos[1] = 'Z';
    dos[0x3C] = 0x80; dos[0x3D] = 0; dos[0x3E] = 0; dos[0x3F] = 0;
    fwrite(dos, 1, 0x80, f);

    // PE signature
    unsigned char sig[4] = {'P','E',0,0};
    fwrite(sig, 1, 4, f);

    // COFF header (20 bytes)
    unsigned char coff[20] = {0};
    coff[0] = 0x64; coff[1] = 0x86; // machine: IMAGE_FILE_MACHINE_AMD64 (0x8664)
    if(!is_pe32plus) { coff[0] = 0x4C; coff[1] = 0x01; } // IMAGE_FILE_MACHINE_I386 (0x14C)
    coff[2] = 2; coff[3] = 0; // number of sections
    coff[16] = oh_sz & 0xFF; coff[17] = (oh_sz >> 8) & 0xFF;
    coff[18] = 0x02; coff[19] = 0x01; // characteristics: executable + 32bit
    if(is_pe32plus) { coff[18] = 0x02; coff[19] = 0x00; } // PE32+: not 32bit
    fwrite(coff, 1, 20, f);

    // Optional header
    unsigned char* opt = calloc(oh_sz, 1);
    // PE32+: 0x020B, PE32: 0x010B
    opt[0] = 0x0B; opt[1] = is_pe32plus ? 0x02 : 0x01;
    opt[2] = 2; opt[3] = 25; // linker version
    // SizeOfCode at 4
    for(int b=0;b<4;b++) { opt[4+b] = (text_vsz >> (b*8)) & 0xFF; }
    // SizeOfInitializedData at 8
    for(int b=0;b<4;b++) { opt[8+b] = (idata_vsz >> (b*8)) & 0xFF; }
    // SizeOfUninitializedData at 12
    // AddressOfEntryPoint at 16
    int aep = text_rva + start_off;
    for(int b=0;b<4;b++) { opt[16+b] = (aep >> (b*8)) & 0xFF; }
    // BaseOfCode at 20
    for(int b=0;b<4;b++) { opt[20+b] = (text_rva >> (b*8)) & 0xFF; }
    if(!is_pe32plus) {
        // BaseOfData at 24 (PE32 only)
        for(int b=0;b<4;b++) { opt[24+b] = (idata_rva >> (b*8)) & 0xFF; }
    }
    int ib_off = is_pe32plus ? 24 : 28;
    for(int b=0;b<(is_pe32plus?8:4);b++) { opt[ib_off+b] = (ib >> (b*8)) & 0xFF; }
    int sa_off = ib_off + (is_pe32plus?8:4);
    for(int b=0;b<4;b++) { opt[sa_off+b] = (sa >> (b*8)) & 0xFF; }
    int fa_off = sa_off + 4;
    for(int b=0;b<4;b++) { opt[fa_off+b] = (fa >> (b*8)) & 0xFF; }
    // OS version info at fa_off+4
    opt[fa_off+4] = 6; opt[fa_off+5] = 0; // MajorOSVersion
    opt[fa_off+6] = 0; opt[fa_off+7] = 0; // MinorOSVersion
    opt[fa_off+8] = 0; opt[fa_off+9] = 0; // MajorImageVersion
    opt[fa_off+10] = 0; opt[fa_off+11] = 0; // MinorImageVersion
    opt[fa_off+12] = 6; opt[fa_off+13] = 0; // MajorSubsystemVersion (Windows 6.0)
    opt[fa_off+14] = 0; opt[fa_off+15] = 0; // MinorSubsystemVersion
    // Win32VersionValue at fa_off+16
    // SizeOfImage at fa_off+20
    int total_vsz = text_rva + text_vsz + idata_vsz;
    for(int b=0;b<4;b++) { opt[fa_off+20+b] = (total_vsz >> (b*8)) & 0xFF; }
    for(int b=0;b<4;b++) { opt[fa_off+24+b] = (hdr_off >> (b*8)) & 0xFF; } // SizeOfHeaders
    // CheckSum at fa_off+28
    // Subsystem at fa_off+32
    opt[fa_off+32] = 3; // IMAGE_SUBSYSTEM_WINDOWS_CUI
    opt[fa_off+33] = 0;
    // DllCharacteristics at fa_off+34
    int data_dir_off;
    if(is_pe32plus) {
        // SizeOfStackReserve at 72, SizeOfStackCommit at 80, SizeOfHeapReserve at 88, SizeOfHeapCommit at 96
        // LoaderFlags at 104, NumberOfRvaAndSizes at 108, DataDir at 112
        data_dir_off = 112;
    } else {
        // SizeOfStackReserve at 72, SizeOfStackCommit at 76, SizeOfHeapReserve at 80, SizeOfHeapCommit at 84
        // LoaderFlags at 88, NumberOfRvaAndSizes at 92, DataDir at 96
        data_dir_off = 96;
    }
    // NumberOfRvaAndSizes
    opt[data_dir_off - 4] = 16; opt[data_dir_off - 3] = 0;
    opt[data_dir_off - 2] = 0; opt[data_dir_off - 1] = 0;
    // Import table data directory (entry 1)
    int dd_off = data_dir_off + 1 * 8;
    for(int b=0;b<4;b++) { opt[dd_off+b] = (idata_rva >> (b*8)) & 0xFF; }
    for(int b=0;b<4;b++) { opt[dd_off+4+b] = (iid_sz >> (b*8)) & 0xFF; }
    // IAT data directory (entry 12)
    int iat_rva_in_idata = iid_sz + int_sz;
    int iat_va = idata_rva + iat_rva_in_idata;
    dd_off = data_dir_off + 12 * 8;
    for(int b=0;b<4;b++) { opt[dd_off+b] = (iat_va >> (b*8)) & 0xFF; }
    for(int b=0;b<4;b++) { opt[dd_off+4+b] = (iat_sz >> (b*8)) & 0xFF; }

    fwrite(opt, 1, oh_sz, f); free(opt);

    // Section table
    unsigned char sect[80] = {0};
    // .text
    memcpy(sect, ".text\0\0\0", 8);
    for(int b=0;b<4;b++) { sect[8+b] = (text_vsz >> (b*8)) & 0xFF; } // VirtualSize
    for(int b=0;b<4;b++) { sect[12+b] = (text_rva >> (b*8)) & 0xFF; } // VirtualAddress
    for(int b=0;b<4;b++) { sect[16+b] = (text_fsz >> (b*8)) & 0xFF; } // SizeOfRawData
    for(int b=0;b<4;b++) { sect[20+b] = (text_off >> (b*8)) & 0xFF; } // PointerToRawData
    sect[36] = 0x20; sect[37] = 0x00; sect[38] = 0x00; sect[39] = 0xE0; // characteristics: code | execute | read | write
    // .idata
    memcpy(sect+40, ".idata\0\0", 8);
    for(int b=0;b<4;b++) { sect[48+b] = (idata_sz >> (b*8)) & 0xFF; } // VirtualSize
    for(int b=0;b<4;b++) { sect[52+b] = (idata_rva >> (b*8)) & 0xFF; } // VirtualAddress
    for(int b=0;b<4;b++) { sect[56+b] = (idata_sz >> (b*8)) & 0xFF; } // SizeOfRawData
    for(int b=0;b<4;b++) { sect[60+b] = (idata_off >> (b*8)) & 0xFF; } // PointerToRawData
    sect[76] = 0x40; sect[77] = 0x00; sect[78] = 0x00; sect[79] = 0xC0; // characteristics: initialized data | read | write
    fwrite(sect, 1, 80, f);

    // Write section data
    // pad to hdr_off
    long cur = ftell(f);
    while(cur < hdr_off) { unsigned char z = 0; fwrite(&z,1,1,f); cur++; }

    fwrite(code, 1, code_len, f);
    // pad .text to file alignment
    cur = ftell(f);
    long text_end = text_off + ((code_len + fa - 1) / fa) * fa;
    while(cur < text_end) { unsigned char z = 0; fwrite(&z,1,1,f); cur++; }

    fwrite(idata, 1, idata_sz, f);
    free(idata);
    fclose(f);
}

// Forward declarations
void CodeGenerator_genExpr(CodeGenerator*, ASTNode*);
void CodeGenerator_genStmt(CodeGenerator*, ASTNode*);
void CodeGenerator_genBlock(CodeGenerator*, ASTNode*);

// ── Expression codegen functions ──

static void gen_int(CodeGenerator* cg, ASTNode* n) { emov_rax_i64(cg, n->iv); }

static int cg_add_float(CodeGenerator* cg, double d) {
    for(int i=0;i<cg->fc_count;i++) if(cg->fconsts[i]==d) return i;
    cg->fconsts[cg->fc_count] = d;
    return cg->fc_count++;
}
static int is_float_expr(CodeGenerator* cg, ASTNode* n) {
    if(n->type == NODE_FLOAT_LITERAL) return 1;
    if(n->type == NODE_IDENTIFIER) {
        int vi = cg_find_var(cg, n->sv);
        if(vi >= 0 && (cg->vars[vi].base_type == TOK_FLOAT || cg->vars[vi].base_type == TOK_DOUBLE)) return 1;
    }
    for(int i=0;i<n->cc;i++) if(is_float_expr(cg, n->c[i])) return 1;
    return 0;
}
static int is_unsigned_expr(CodeGenerator* cg, ASTNode* n) {
    if(n->type == NODE_IDENTIFIER) {
        int vi = cg_find_var(cg, n->sv);
        if(vi >= 0 && cg->vars[vi].usign) return 1;
    }
    for(int i=0;i<n->cc;i++) if(is_unsigned_expr(cg, n->c[i])) return 1;
    return 0;
}
static void gen_float(CodeGenerator* cg, ASTNode* n) {
    double d; memcpy(&d, &n->iv, 8);
    int fi = cg_add_float(cg, d);
    cg->float_fixups[cg->float_fixup_count].off = cg->code_len;
    cg->float_fixups[cg->float_fixup_count].fi = fi;
    cg->float_fixup_count++;
    emovsd_xmm0_rip(cg);
    emovq_rax_xmm0(cg);
}
static void gen_ftoa(CodeGenerator* cg, ASTNode* n) {
    int L_not_zero = cg->label_counter++;
    int L_pos = cg->label_counter++;
    int L_loop = cg->label_counter++;
    int L_neg_done = cg->label_counter++;
    int L_end = cg->label_counter++;
    int buf_idx = cg_get_str(cg, "                                                               ");
    CodeGenerator_genExpr(cg, n->c[0]);
    epush_rax(cg);
    elea_rax_rip(cg, buf_idx);
    e1(cg,0x49);e1(cg,0x89);e1(cg,0xC1);  // mov r9, rax  (buffer base)
    epop_rax(cg);
    e1(cg,0x4D);e1(cg,0x8D);e1(cg,0x51);e1(cg,63);  // lea r10, [r9+63] (end)
    e1(cg,0x41);e1(cg,0xC6);e1(cg,0x02);e1(cg,0);  // mov byte [r10], 0
    e1(cg,0x49);e1(cg,0xFF);e1(cg,0xCA);  // dec r10
    for(int i=0;i<6;i++){
        e1(cg,0x41);e1(cg,0xC6);e1(cg,0x02);e1(cg,0x30);  // mov byte [r10], '0'
        e1(cg,0x49);e1(cg,0xFF);e1(cg,0xCA);  // dec r10
    }
    e1(cg,0x41);e1(cg,0xC6);e1(cg,0x02);e1(cg,0x2E);  // mov byte [r10], '.'
    e1(cg,0x49);e1(cg,0xFF);e1(cg,0xCA);  // dec r10
    ecmp_rax_0(cg);
    ejne(cg, L_not_zero);
    e1(cg,0x41);e1(cg,0xC6);e1(cg,0x02);e1(cg,0x30);  // mov byte [r10], '0'
    e1(cg,0x49);e1(cg,0xFF);e1(cg,0xCA);  // dec r10
    ejmp(cg, L_end);
    def_label(cg, L_not_zero);
    e1(cg,0x4D);e1(cg,0x31);e1(cg,0xC0);  // xor r8,r8
    ecmp_rax_0(cg);
    ejns(cg, L_pos);
    e1(cg,0x4D);e1(cg,0xB0);e1(cg,0x01);  // mov r8b, 1
    eneg_rax(cg);
    def_label(cg, L_pos);
    emov_rbx_i32(cg, 10);
    def_label(cg, L_loop);
    exor_rdx_rdx(cg);
    ediv_rbx(cg);
    e1(cg,0x80);e1(cg,0xC2);e1(cg,0x30);  // add dl, '0'
    e1(cg,0x41);e1(cg,0x88);e1(cg,0x12);  // mov [r10], dl
    e1(cg,0x49);e1(cg,0xFF);e1(cg,0xCA);  // dec r10
    ecmp_rax_0(cg);
    ejne(cg, L_loop);
    e1(cg,0x49);e1(cg,0xFF);e1(cg,0xC2);  // inc r10 (back to first digit)
    etest_r8_r8(cg);
    eje(cg, L_neg_done);
    e1(cg,0x49);e1(cg,0xFF);e1(cg,0xCA);  // dec r10
    e1(cg,0x41);e1(cg,0xC6);e1(cg,0x02);e1(cg,0x2D);  // mov byte [r10], '-'
    def_label(cg, L_neg_done);
    def_label(cg, L_end);
    e1(cg,0x4C);e1(cg,0x89);e1(cg,0xD0);  // mov rax, r10
}
static void gen_deref(CodeGenerator* cg, ASTNode* n) {
    CodeGenerator_genExpr(cg, n->c[0]);
    int deref_sz = 8;
    if(n->c[0]->type == NODE_IDENTIFIER) {
        int vi = cg_find_var(cg, n->c[0]->sv);
        if(vi >= 0) deref_sz = cg->vars[vi].size;
    }
    if(deref_sz <= 1) { e1(cg,0x48);e1(cg,0x0F);e1(cg,0xB6);e1(cg,0x00); }
    else if(deref_sz <= 2) { e1(cg,0x48);e1(cg,0x0F);e1(cg,0xB7);e1(cg,0x00); }
    else if(deref_sz <= 4) { e1(cg,0x8B);e1(cg,0x00); }
    else { e1(cg,0x48);e1(cg,0x8B);e1(cg,0x00); }
}
static void gen_addr(CodeGenerator* cg, ASTNode* n) {
    ASTNode* target = n->c[0];
    if(target->type == NODE_IDENTIFIER) {
        int vi = cg_find_var(cg, target->sv);
        if(vi >= 0) { elea_rax_rbp(cg, cg->vars[vi].offset); return; }
        int gi = cg_find_global(cg, target->sv);
        if(gi >= 0) { elea_rax_rip(cg, gi); return; }
        if(cg->cur_func[0]) {
            char mangled[512];
            snprintf(mangled, sizeof(mangled), "@%s.%s", cg->cur_func, target->sv);
            gi = cg_find_global(cg, mangled);
            if(gi >= 0) { elea_rax_rip(cg, gi); return; }
        }
    } else if(target->type == NODE_ARRAY_ACCESS) {
        CodeGenerator_genExpr(cg, target->c[0]);
        emov_rdi_rax(cg);
        int vi = cg_find_var(cg, target->sv);
        if(vi >= 0) {
            elea_rax_rbp(cg, cg->vars[vi].offset);
        } else {
            int gi = cg_find_global(cg, target->sv);
            if(gi >= 0) elea_rax_rip(cg, gi);
            else { exor_rax_rax(cg); return; }
        }
        int sz = 8;
        if(vi >= 0 && cg->vars[vi].base_type == TOK_CHAR) sz = 1;
        if(sz <= 1) { e1(cg,0x48);e1(cg,0x01);e1(cg,0xF8); }  // add rax, rdi (byte index)
        else if(sz == 2) { e1(cg,0x48);e1(cg,0x8D);e1(cg,0x04);e1(cg,0x7C); }  // lea rax, [rax+rdi*2]
        else if(sz <= 4) { e1(cg,0x48);e1(cg,0x8D);e1(cg,0x04);e1(cg,0xB8); }  // lea rax, [rax+rdi*4]
        else { e1(cg,0x48);e1(cg,0x8D);e1(cg,0x04);e1(cg,0xF8); }  // lea rax, [rax+rdi*8]
        return;
    }
    exor_rax_rax(cg);
}
static void gen_str(CodeGenerator* cg, ASTNode* n) {
    int idx = cg_get_str(cg, n->sv);
    elea_rax_rip(cg, idx);
}
static void gen_id(CodeGenerator* cg, ASTNode* n) {
    int vi = cg_find_var(cg, n->sv);
    if(vi>=0) {
        int sz = cg->vars[vi].size, off = cg->vars[vi].offset;
        int uns = cg->vars[vi].usign;
        emov_rax_rbp(cg, off, sz, uns);
        return;
    }
    int gi = cg_find_global(cg, n->sv);
    if(gi>=0) { emov_rax_rip(cg, gi); return; }
    if(cg->cur_func[0]) {
        char mangled[512];
        snprintf(mangled, sizeof(mangled), "@%s.%s", cg->cur_func, n->sv);
        gi = cg_find_global(cg, mangled);
        if(gi >= 0) { emov_rax_rip(cg, gi); return; }
    }
    int di = cg_find_def(cg, n->sv);
    if(di>=0) {
        if(cg->defs[di].is_str) elea_rax_rip(cg, cg->defs[di].val);
        else emov_rax_i64(cg, cg->defs[di].val);
        return;
    }
    exor_rax_rax(cg);
}
static void gen_binop(CodeGenerator* cg, ASTNode* n) {
    CodeGenerator_genExpr(cg, n->c[0]); epush_rax(cg);
    CodeGenerator_genExpr(cg, n->c[1]); epop_rcx(cg);
}
static void gen_cmpop(CodeGenerator* cg, ASTNode* n, int cc) {
    CodeGenerator_genExpr(cg, n->c[0]); epush_rax(cg);
    CodeGenerator_genExpr(cg, n->c[1]); epop_rcx(cg);
    ecmp_rcx_rax(cg); esetcc_al(cg, cc); emovzx_rax_al(cg);
}
static void gen_fcmpop(CodeGenerator* cg, ASTNode* n, int cc) {
    CodeGenerator_genExpr(cg, n->c[0]); epush_rax(cg);
    CodeGenerator_genExpr(cg, n->c[1]); epop_rcx(cg);
    emovq_xmm0_rcx(cg); emovq_xmm1_rax(cg);
    eucomisd(cg); esetcc_al(cg, cc); emovzx_rax_al(cg);
}
static void gen_eqeq(CodeGenerator* cg, ASTNode* n) {
    if(is_float_expr(cg, n)) gen_fcmpop(cg, n, 4); else gen_cmpop(cg, n, 4);
}
static void gen_ne(CodeGenerator* cg, ASTNode* n) {
    if(is_float_expr(cg, n)) gen_fcmpop(cg, n, 5); else gen_cmpop(cg, n, 5);
}
static void gen_lt(CodeGenerator* cg, ASTNode* n) {
    if(is_float_expr(cg, n)) gen_fcmpop(cg, n, 2);
    else if(is_unsigned_expr(cg, n)) gen_cmpop(cg, n, 0x2);
    else gen_cmpop(cg, n, 0xC);
}
static void gen_gt(CodeGenerator* cg, ASTNode* n) {
    if(is_float_expr(cg, n)) gen_fcmpop(cg, n, 7);
    else if(is_unsigned_expr(cg, n)) gen_cmpop(cg, n, 0x7);
    else gen_cmpop(cg, n, 0xF);
}
static void gen_ge(CodeGenerator* cg, ASTNode* n) {
    if(is_float_expr(cg, n)) gen_fcmpop(cg, n, 3);
    else if(is_unsigned_expr(cg, n)) gen_cmpop(cg, n, 0x3);
    else gen_cmpop(cg, n, 0xD);
}
static void gen_le(CodeGenerator* cg, ASTNode* n) {
    if(is_float_expr(cg, n)) gen_fcmpop(cg, n, 6);
    else if(is_unsigned_expr(cg, n)) gen_cmpop(cg, n, 0x6);
    else gen_cmpop(cg, n, 0xE);
}
static void gen_add(CodeGenerator* cg, ASTNode* n) {
    if(is_float_expr(cg, n)) {
        CodeGenerator_genExpr(cg, n->c[0]); epush_rax(cg);
        CodeGenerator_genExpr(cg, n->c[1]); epop_rcx(cg);
        emovq_xmm0_rcx(cg); emovq_xmm1_rax(cg); eaddsd(cg); emovq_rax_xmm0(cg);
    } else { gen_binop(cg, n); eadd_rax_rcx(cg); }
}
static void gen_sub(CodeGenerator* cg, ASTNode* n) {
    if(is_float_expr(cg, n)) {
        CodeGenerator_genExpr(cg, n->c[0]); epush_rax(cg);
        CodeGenerator_genExpr(cg, n->c[1]); epop_rcx(cg);
        emovq_xmm0_rcx(cg); emovq_xmm1_rax(cg); esubsd(cg); emovq_rax_xmm0(cg);
    } else {
        CodeGenerator_genExpr(cg, n->c[0]); epush_rax(cg);
        CodeGenerator_genExpr(cg, n->c[1]); epop_rcx(cg);
        esub_rcx_rax(cg); emov_rax_rcx(cg);
    }
}
static void gen_mul(CodeGenerator* cg, ASTNode* n) {
    if(is_float_expr(cg, n)) {
        CodeGenerator_genExpr(cg, n->c[0]); epush_rax(cg);
        CodeGenerator_genExpr(cg, n->c[1]); epop_rcx(cg);
        emovq_xmm0_rcx(cg); emovq_xmm1_rax(cg); emulsd(cg); emovq_rax_xmm0(cg);
    } else { gen_binop(cg, n); eimul_rax_rcx(cg); }
}
static void gen_div(CodeGenerator* cg, ASTNode* n) {
    if(is_float_expr(cg, n)) {
        CodeGenerator_genExpr(cg, n->c[0]); epush_rax(cg);
        CodeGenerator_genExpr(cg, n->c[1]); epop_rcx(cg);
        emovq_xmm0_rcx(cg); emovq_xmm1_rax(cg); edivsd(cg); emovq_rax_xmm0(cg);
    } else if(is_unsigned_expr(cg, n)) {
        CodeGenerator_genExpr(cg, n->c[1]); epush_rax(cg);
        CodeGenerator_genExpr(cg, n->c[0]); epop_rcx(cg);
        exor_rdx_rdx(cg); ediv_rcx(cg);
    } else {
        CodeGenerator_genExpr(cg, n->c[1]); epush_rax(cg);
        CodeGenerator_genExpr(cg, n->c[0]); epop_rcx(cg);
        ecqo(cg); eidiv_rcx(cg);
    }
}
static void gen_mod(CodeGenerator* cg, ASTNode* n) {
    CodeGenerator_genExpr(cg, n->c[1]); epush_rax(cg);
    CodeGenerator_genExpr(cg, n->c[0]); epop_rcx(cg);
    if(is_unsigned_expr(cg, n)) {
        exor_rdx_rdx(cg); ediv_rcx(cg); emov_rax_rdx(cg);
    } else {
        ecqo(cg); eidiv_rcx(cg); emov_rax_rdx(cg);
    }
}
static void gen_xor(CodeGenerator* cg, ASTNode* n) {
    gen_binop(cg, n); exor_rax_rcx(cg);
}
static void gen_and(CodeGenerator* cg, ASTNode* n) {
    int lbl = cg->label_counter++, end = cg->label_counter++;
    CodeGenerator_genExpr(cg, n->c[0]); ecmp_rax_0(cg); eje(cg, lbl);
    CodeGenerator_genExpr(cg, n->c[1]); ecmp_rax_0(cg); eje(cg, lbl);
    emov_rax_i32(cg, 1); ejmp(cg, end);
    def_label(cg, lbl); exor_rax_rax(cg);
    def_label(cg, end);
}
static void gen_or(CodeGenerator* cg, ASTNode* n) {
    int lbl = cg->label_counter++, end = cg->label_counter++;
    CodeGenerator_genExpr(cg, n->c[0]); ecmp_rax_0(cg); ejne(cg, lbl);
    CodeGenerator_genExpr(cg, n->c[1]); ecmp_rax_0(cg); ejne(cg, lbl);
    exor_rax_rax(cg); ejmp(cg, end);
    def_label(cg, lbl); emov_rax_i32(cg, 1);
    def_label(cg, end);
}
static void gen_ternary(CodeGenerator* cg, ASTNode* n) {
    int L_false = cg->label_counter++, L_end = cg->label_counter++;
    CodeGenerator_genExpr(cg, n->c[0]); ecmp_rax_0(cg); eje(cg, L_false);
    CodeGenerator_genExpr(cg, n->c[1]); ejmp(cg, L_end);
    def_label(cg, L_false);
    CodeGenerator_genExpr(cg, n->c[2]);
    def_label(cg, L_end);
}
static void gen_bitor(CodeGenerator* cg, ASTNode* n) {
    gen_binop(cg, n); eor_rax_rcx(cg);
}
static void gen_bitand(CodeGenerator* cg, ASTNode* n) {
    gen_binop(cg, n); eand_rax_rcx(cg);
}
static void gen_bitnot(CodeGenerator* cg, ASTNode* n) {
    if(n->cc>0) CodeGenerator_genExpr(cg, n->c[0]);
    enot_rax(cg);
}
static void gen_shr(CodeGenerator* cg, ASTNode* n) {
    CodeGenerator_genExpr(cg, n->c[0]); epush_rax(cg);
    CodeGenerator_genExpr(cg, n->c[1]); emov_rcx_rax(cg);
    epop_rax(cg); eshr_rax_cl(cg);
}
static void gen_shl(CodeGenerator* cg, ASTNode* n) {
    CodeGenerator_genExpr(cg, n->c[0]); epush_rax(cg);
    CodeGenerator_genExpr(cg, n->c[1]); emov_rcx_rax(cg);
    epop_rax(cg); eshl_rax_cl(cg);
}
static void gen_dot(CodeGenerator* cg, ASTNode* n) {
    if(n->cc<1||!n->c[0]||n->c[0]->type!=NODE_IDENTIFIER) { exor_rax_rax(cg); return; }
    int vi = cg_find_var(cg, n->c[0]->sv);
    if(vi<0) { error(cg->ec, "unknown variable '%s'", n->c[0]->sv);
}
    int stype = cg->vars[vi].stype_idx;
    if(stype<0) { error(cg->ec, "'%s' is not a struct", n->c[0]->sv);
}
    int fo = -1, fs = 8;
    for(int i=0;i<struct_types[stype].fcount;i++)
        if(!strcmp(struct_types[stype].fields[i].name,n->sv)) { fo=struct_types[stype].fields[i].offset; fs=struct_types[stype].fields[i].size; break; }
    if(fo<0) { error(cg->ec, "no field '%s' in '%s'", n->sv, struct_types[stype].name);
}
    int off = cg->vars[vi].offset + fo;
    emov_rax_rbp(cg, off, fs, 0);
}
static int pe_reg(const char* dll, const char* func) {
    int di;
    for(di=0; di<dll_import_count; di++)
        if(!strcmp(dll_imports[di].name, dll)) goto found;
    if(di >= MAX_DLLS) return -1;
    dll_imports[di].name = strdup(dll);
    dll_imports[di].fcount = 0;
    dll_import_count++;
found:;
    DllImport* imp = &dll_imports[di];
    int fi;
    for(fi=0; fi<imp->fcount; fi++)
        if(!strcmp(imp->funcs[fi], func)) goto foundf;
    if(fi >= MAX_IMPORTS_PER_DLL) return -1;
    imp->funcs[fi] = strdup(func);
    imp->fcount++;
foundf:;
    int slot = 0;
    for(int i=0; i<di; i++) slot += dll_imports[i].fcount;
    slot += fi;
    return slot;
}
static void pe_emit_call(CodeGenerator* cg, int slot) {
    dll_fixups[dll_fixup_count].code_offset = cg->code_len;
    dll_fixups[dll_fixup_count].iat_slot = slot;
    dll_fixup_count++;
    e1(cg, 0xFF); e1(cg, 0x15);
    e4(cg, 0);
}
static void gen_extern(CodeGenerator* cg, ASTNode* n) {
    error_at(cg->ec, n->line, n->col, "extern", "extern \"System\" has been removed; use __asm__ instead");
    (void)n;
}
static void gen_write(CodeGenerator* cg, ASTNode* n) {
    if(n->cc>0) CodeGenerator_genExpr(cg, n->c[0]);
    emov_rsi_rax(cg); emov_rdi_rsi(cg); exor_rax_rax(cg);
    emov_rcx_i32(cg, -1); erepne_scasb(cg); enot_rcx(cg); edec_rcx(cg);
    emov_rdx_rcx(cg); emov_rax_i32(cg, 1); emov_rdi_i32(cg, 1);
    esyscall(cg);
}


static void check_args(CodeGenerator* cg, ASTNode* n, int fi) {
    if(fi < 0 || fi >= cg->fcount) return;
    FuncInfo* f = &cg->funcs[fi];
    if(f->pcount == 0) return;
    int nargs = n->cc;
    for(int i = 0; i < nargs && i < f->pcount && i < MAX_PARAMS; i++) {
        ASTNode* arg = n->c[i];
        TokenType ptype = f->ptypes[i];
        int arg_stype = -1;
        TokenType arg_type = TOK_EOF;
        int known = 0;
        switch(arg->type) {
            case NODE_INT_LITERAL: arg_type = TOK_INT; known = 1; break;
            case NODE_STRING_LITERAL: known = 0; break;
            case NODE_IDENTIFIER: {
                int vi = cg_find_var(cg, arg->sv);
                if(vi >= 0) { arg_type = cg->vars[vi].base_type; arg_stype = cg->vars[vi].stype_idx; known = 1; }
                break;
            }
            default: break;
        }
        if(!known) continue;
        int param_is_struct = (ptype == TOK_IDENTIFIER && f->pstypes[i] != NULL);
        int arg_is_struct = (arg_stype >= 0);
        if(param_is_struct != arg_is_struct) {
            error_at(cg->ec, n->c[i]->line, n->c[i]->col, "type", "argument %d type mismatch in call to '%s': expected %s%s, got %s%s",
                i+1, n->sv,
                param_is_struct ? f->pstypes[i] : tok_names[ptype],
                param_is_struct ? "" : "",
                arg_is_struct ? "struct" : tok_names[arg_type==TOK_EOF?TOK_INT:arg_type],
                arg_is_struct ? "" : "");
        }
    }
}

static void emit_hex(CodeGenerator* cg, char* hex) {
    int len = strlen(hex);
    for(int i = 0; i+1 < len; i += 2) {
        char tmp[3] = {hex[i], hex[i+1], 0};
        e1(cg, (unsigned char)strtoul(tmp, NULL, 16));
    }
}

/* Evaluate every argument before loading any argument register.  Nested
 * calls in later arguments (for example white()) clobber the registers that
 * earlier arguments were staged in, so every value is first pushed here.
 * Returns the number of stack arguments that must be released after call. */
static int gen_call_args(CodeGenerator* cg, ASTNode* n) {
    static const int param_regs[] = {-1, 7, 6, 2, 1, 8, 9};
    int count = n->cc;
    if(count > MAX_PARAMS) count = MAX_PARAMS;
    for(int i = count - 1; i >= 0; i--) {
        CodeGenerator_genExpr(cg, n->c[i]);
        epush_rax(cg);
    }
    if(count > 0) epop_rax(cg);
    for(int i = 1; i < count && i < 7; i++) epop_reg(cg, param_regs[i]);
    return count > 7 ? count - 7 : 0;
}

static void gen_fcall(CodeGenerator* cg, ASTNode* n) {
    int fi = -1;
    if(cg->cur_func[0]) {
        char* dot = strrchr(cg->cur_func, '.');
        if(dot) {
            int nlen = dot - cg->cur_func;
            char buf[512];
            memcpy(buf, cg->cur_func, nlen);
            buf[nlen] = '.';
            strcpy(buf + nlen + 1, n->sv);
            for(int i=0;i<cg->fcount;i++) if(!strcmp(cg->funcs[i].name,buf)) { fi = i; break; }
        }
    }
    if(fi < 0) {
        for(int ni=0;ni<cg->nscount;ni++) {
            char buf[512];
            snprintf(buf, sizeof(buf), "%s.%s", cg->namespaces[ni], n->sv);
            for(int i=0;i<cg->fcount;i++) if(!strcmp(cg->funcs[i].name,buf)) { fi = i; break; }
            if(fi >= 0) break;
        }
    }
    if(fi < 0) {
        for(int i=0;i<cg->fcount;i++) if(!strcmp(cg->funcs[i].name,n->sv)) { fi = i; break; }
    }
    if(fi < 0) { error_at(cg->ec, n->line, n->col, "unknown", "'%s' was not declared in this scope", n->sv); return; }
    if(cg->funcs[fi].asm_bytes) {
        int stack_args = gen_call_args(cg, n);
        emit_hex(cg, cg->funcs[fi].asm_bytes);
        if(stack_args) eadd_rsp_imm8(cg, stack_args * 8);
        return;
    }
    check_args(cg, n, fi);
    if(cg->funcs[fi].pcount > 0 && cg->funcs[fi].parray[0] == 2 && n->cc > 0) {
        int asz = (n->cc + 1) * 8;
        if(asz < 128) esub_rsp_imm8(cg, asz);
        else esub_rsp_i32(cg, asz);
        for(int ai = 0; ai < n->cc; ai++) {
            CodeGenerator_genExpr(cg, n->c[ai]);
            emov_rsp_rax(cg, ai * 8);
        }
        exor_rax_rax(cg);
        emov_rsp_rax(cg, n->cc * 8);
        emov_rax_rsp0(cg);
        int lbl = cg->funcs[fi].func_label;
        if(lbl<0) { error(cg->ec, "function '%s' has no label", n->sv); return; }
        ecall(cg, lbl);
        if(asz < 128) eadd_rsp_imm8(cg, asz);
        else eadd_rsp_i32(cg, asz);
        return;
    }
    int stack_args = gen_call_args(cg, n);
    int lbl = cg->funcs[fi].func_label;
    if(lbl<0) { error(cg->ec, "function '%s' has no label", n->sv); return; }
    ecall(cg, lbl);
    if(stack_args) eadd_rsp_imm8(cg, stack_args * 8);
}
static void gen_mcall(CodeGenerator* cg, ASTNode* n) {
    char* colon = strchr(n->sv, ':');
    if(!colon){error(cg->ec, "bad module call '%s'", n->sv); return; }
    char* funcname = colon + 1;
    int fi = -1;
    char full[512];
    int nslen = (int)(colon - n->sv);
    snprintf(full, sizeof(full), "%.*s.%s", nslen, n->sv, funcname);
    for(int i=0;i<cg->fcount;i++) if(!strcmp(cg->funcs[i].name, full)) { fi = i; break; }
    if(fi < 0) fi = find_func_ns(cg, funcname, NULL);
    if(fi < 0) { error_at(cg->ec, n->line, n->col, "unknown", "'%s' was not declared in namespace", n->sv); return; }
    check_args(cg, n, fi);
    if(cg->funcs[fi].pcount > 0 && cg->funcs[fi].parray[0] == 2 && n->cc > 0) {
        int asz = (n->cc + 1) * 8;
        if(asz < 128) esub_rsp_imm8(cg, asz);
        else esub_rsp_i32(cg, asz);
        for(int ai = 0; ai < n->cc; ai++) {
            CodeGenerator_genExpr(cg, n->c[ai]);
            emov_rsp_rax(cg, ai * 8);
        }
        exor_rax_rax(cg);
        emov_rsp_rax(cg, n->cc * 8);
        emov_rax_rsp0(cg);
        int lbl = cg->funcs[fi].func_label;
        if(lbl<0) { error(cg->ec, "function '%s' has no label", funcname); return; }
        ecall(cg, lbl);
        if(asz < 128) eadd_rsp_imm8(cg, asz);
        else eadd_rsp_i32(cg, asz);
        return;
    }
    int stack_args = gen_call_args(cg, n);
    int lbl = cg->funcs[fi].func_label;
    if(lbl<0) { error(cg->ec, "function '%s' has no label", funcname); return; }
    ecall(cg, lbl);
    if(stack_args) eadd_rsp_imm8(cg, stack_args * 8);
}
static void gen_array_access(CodeGenerator* cg, ASTNode* n) {
    int vi = cg_find_var(cg, n->sv);
    if(vi >= 0) {
        int uns = cg->vars[vi].usign;
        if(cg->vars[vi].ptr > 0) {
            CodeGenerator_genExpr(cg, n->c[0]); emov_rcx_rax(cg);
            emov_rax_rbp(cg, cg->vars[vi].offset, 8, 0);
            int sz = cg->vars[vi].size;
            if(cg->vars[vi].base_type == TOK_CHAR) sz = 1;
            if(sz <= 1) { e1(cg,0x48);e1(cg,0x0F);e1(cg,uns?0xB6:0xBE);e1(cg,0x04);e1(cg,0x08); }
            else if(sz == 2) { e1(cg,0x48);e1(cg,0x0F);e1(cg,uns?0xB7:0xBF);e1(cg,0x04);e1(cg,0x48); }
            else if(sz <= 4) { if(uns) { e1(cg,0x48);e1(cg,0x8B);e1(cg,0x04);e1(cg,0x88); } else { e1(cg,0x48);e1(cg,0x63);e1(cg,0x04);e1(cg,0x88); } }
            else { e1(cg,0x48);e1(cg,0x8B);e1(cg,0x04);e1(cg,0xC8); }
            return;
        }
        int sz = cg->vars[vi].size, off = cg->vars[vi].offset;
        CodeGenerator_genExpr(cg, n->c[0]); emov_rcx_rax(cg);
        if(uns && sz < 8) { // unsigned small load: use movzx
            if(sz==1) { e1(cg,0x48);e1(cg,0x0F);e1(cg,0xB6);e1(cg,0x84);esib(cg,0,1,5);e4(cg,off); }
            else { e1(cg,0x48);e1(cg,0x0F);e1(cg,0xB7);e1(cg,0x84);esib(cg,1,1,5);e4(cg,off); }
        } else { eload_array(cg, off, sz); }
        return;
    }
    int di = cg_find_def(cg, n->sv);
    if(di >= 0 && !cg->defs[di].is_str) {
        unsigned long long base = cg->defs[di].val;
        CodeGenerator_genExpr(cg, n->c[0]); emov_rcx_rax(cg);
        emov_rdi_i64(cg, base);
        eload_rdi_rcx(cg, 1, 2, 1);
        return;
    }
    error(cg->ec, "unknown array '%s'", n->sv);
}
static void gen_sysout(CodeGenerator* cg, ASTNode* n) { if(n->cc>0) CodeGenerator_genExpr(cg, n->c[0]); }
static void gen_postinc(CodeGenerator* cg, ASTNode* n) {
    ASTNode* target = n->c[0];
    if(target->type == NODE_IDENTIFIER) {
        int vi = cg_find_var(cg, target->sv);
        if(vi >= 0) {
            emov_rax_rbp(cg, cg->vars[vi].offset, cg->vars[vi].size, 0);
            epush_rax(cg);
            eadd_rax_i32(cg, 1);
            emov_rbp_rax(cg, cg->vars[vi].offset, cg->vars[vi].size);
            epop_rax(cg);
            return;
        }
        int gi = cg_find_global(cg, target->sv);
        if(gi >= 0) {
            emov_rax_rip(cg, gi);
            epush_rax(cg);
            eadd_rax_i32(cg, 1);
            estore_rax_rip(cg, gi);
            epop_rax(cg);
            return;
        }
        if(cg->cur_func[0]) {
            char mangled[512];
            snprintf(mangled, sizeof(mangled), "@%s.%s", cg->cur_func, target->sv);
            gi = cg_find_global(cg, mangled);
            if(gi >= 0) {
                emov_rax_rip(cg, gi);
                epush_rax(cg);
                eadd_rax_i32(cg, 1);
                estore_rax_rip(cg, gi);
                epop_rax(cg);
                return;
            }
        }
    }
}
static void gen_postdec(CodeGenerator* cg, ASTNode* n) {
    ASTNode* target = n->c[0];
    if(target->type == NODE_IDENTIFIER) {
        int vi = cg_find_var(cg, target->sv);
        if(vi >= 0) {
            emov_rax_rbp(cg, cg->vars[vi].offset, cg->vars[vi].size, 0);
            epush_rax(cg);
            esub_rax_i32(cg, 1);
            emov_rbp_rax(cg, cg->vars[vi].offset, cg->vars[vi].size);
            epop_rax(cg);
            return;
        }
        int gi = cg_find_global(cg, target->sv);
        if(gi >= 0) {
            emov_rax_rip(cg, gi);
            epush_rax(cg);
            esub_rax_i32(cg, 1);
            estore_rax_rip(cg, gi);
            epop_rax(cg);
            return;
        }
        if(cg->cur_func[0]) {
            char mangled[512];
            snprintf(mangled, sizeof(mangled), "@%s.%s", cg->cur_func, target->sv);
            gi = cg_find_global(cg, mangled);
            if(gi >= 0) {
                emov_rax_rip(cg, gi);
                epush_rax(cg);
                esub_rax_i32(cg, 1);
                estore_rax_rip(cg, gi);
                epop_rax(cg);
                return;
            }
        }
    }
}
static void gen_assign(CodeGenerator* cg, ASTNode* n) {
    CodeGenerator_genExpr(cg, n->c[1]);
    ASTNode* target = n->c[0];
    if(target->type == NODE_IDENTIFIER) {
        int vi = cg_find_var(cg, target->sv);
        if(vi >= 0) { emov_rbp_rax(cg, cg->vars[vi].offset, cg->vars[vi].size); return; }
        int gi = cg_find_global(cg, target->sv);
        if(gi >= 0) { estore_rax_rip(cg, gi); return; }
        if(cg->cur_func[0]) {
            char mangled[512];
            snprintf(mangled, sizeof(mangled), "@%s.%s", cg->cur_func, target->sv);
            gi = cg_find_global(cg, mangled);
            if(gi >= 0) { estore_rax_rip(cg, gi); return; }
        }
        error(cg->ec, "unknown variable '%s'", target->sv);
    } else if(target->type == NODE_ARRAY_ACCESS) {
        epush_rax(cg);
        CodeGenerator_genExpr(cg, target->c[0]);
        epop_rcx(cg);
        int vi = cg_find_var(cg, target->sv);
        if(vi >= 0) {
            if(cg->vars[vi].ptr > 0) {
                int sz = cg->vars[vi].size;
                if(cg->vars[vi].base_type == TOK_CHAR) sz = 1;
                epush_rcx(cg); emov_rcx_rax(cg);
                emov_rax_rbp(cg, cg->vars[vi].offset, 8, 0);
                e1(cg,0x5A);  // pop rdx
                if(sz <= 1) { e1(cg,0x88);e1(cg,0x14);e1(cg,0x08); }
                else if(sz == 2) { e1(cg,0x66);e1(cg,0x89);e1(cg,0x14);e1(cg,0x48); }
                else if(sz <= 4) { e1(cg,0x89);e1(cg,0x14);e1(cg,0x88); }
                else { e1(cg,0x48);e1(cg,0x89);e1(cg,0x14);e1(cg,0xC8); }
            } else {
                int sz = cg->vars[vi].size, off = cg->vars[vi].offset;
                epush_rcx(cg); emov_rcx_rax(cg); epop_rax(cg);
                estore_array(cg, off, sz);
            }
        } else {
            int di = cg_find_def(cg, target->sv);
            if(di >= 0 && !cg->defs[di].is_str) {
                unsigned long long base = cg->defs[di].val;
                epush_rcx(cg); emov_rcx_rax(cg); epop_rax(cg);
                emov_rdi_i64(cg, base);
                estore_rdi_rcx(cg, 1, 2);
            } else { error(cg->ec, "unknown array '%s'", target->sv);
}
        }
    } else if(target->type == NODE_DOT_ACCESS) {
        if(target->cc>0 && target->c[0]->type==NODE_IDENTIFIER) {
            int vi = cg_find_var(cg, target->c[0]->sv);
            if(vi<0) { error(cg->ec, "unknown variable '%s'", target->c[0]->sv);
}
            int stype = cg->vars[vi].stype_idx;
            if(stype<0) { error(cg->ec, "'%s' is not a struct", target->c[0]->sv);
}
            int fo=-1, fs=8;
            for(int i=0;i<struct_types[stype].fcount;i++)
                if(!strcmp(struct_types[stype].fields[i].name,target->sv)) { fo=struct_types[stype].fields[i].offset; fs=struct_types[stype].fields[i].size; break; }
            if(fo<0) { error(cg->ec, "no field '%s' in '%s'", target->sv, struct_types[stype].name);
}
            emov_rbp_rax(cg, cg->vars[vi].offset + fo, fs);
        }
    } else if(target->type == NODE_DEREF) {
        epush_rax(cg);
        CodeGenerator_genExpr(cg, target->c[0]);
        emov_rdi_rax(cg);
        epop_rax(cg);
        int deref_sz = 8;
        if(target->c[0]->type == NODE_IDENTIFIER) {
            int vi = cg_find_var(cg, target->c[0]->sv);
            if(vi >= 0) deref_sz = cg->vars[vi].size;
        }
        if(deref_sz <= 1) { e1(cg,0x88);e1(cg,0x07); }
        else if(deref_sz <= 2) { e1(cg,0x66);e1(cg,0x89);e1(cg,0x07); }
        else if(deref_sz <= 4) { e1(cg,0x89);e1(cg,0x07); }
        else { e1(cg,0x48);e1(cg,0x89);e1(cg,0x07); }
    }
}

// Dispatch table for expressions (indexed by NodeType)
void CodeGenerator_genExpr(CodeGenerator* cg, ASTNode* n) {
    if(!n) { exor_rax_rax(cg); return; }
    static void (*const table[])(CodeGenerator*, ASTNode*) = {
        [NODE_INT_LITERAL] = gen_int,
        [NODE_FLOAT_LITERAL] = gen_float,
        [NODE_STRING_LITERAL] = gen_str,
        [NODE_IDENTIFIER] = gen_id,
        [NODE_ARRAY_ACCESS] = gen_array_access,
        [NODE_EQEQ] = gen_eqeq, [NODE_NE] = gen_ne,
        [NODE_LT] = gen_lt, [NODE_GT] = gen_gt,
        [NODE_GE] = gen_ge, [NODE_LE] = gen_le,
        [NODE_ADD] = gen_add, [NODE_SUB] = gen_sub, [NODE_MUL] = gen_mul, [NODE_DIV] = gen_div, [NODE_MOD] = gen_mod,
        [NODE_AND] = gen_and, [NODE_OR] = gen_or,
        [NODE_BITOR] = gen_bitor, [NODE_BITAND] = gen_bitand, [NODE_XOR] = gen_xor, [NODE_SHR] = gen_shr, [NODE_SHL] = gen_shl, [NODE_BITNOT] = gen_bitnot,
        [NODE_DOT_ACCESS] = gen_dot,
        [NODE_EXTERN_CALL] = gen_extern,
        [NODE_WRITE_CALL] = gen_write,
        [NODE_FUNC_CALL] = gen_fcall,
        [NODE_MODULE_CALL] = gen_mcall,
        [NODE_SYSOUT_CALL] = gen_sysout,
        [NODE_DEREF] = gen_deref,
        [NODE_ADDR] = gen_addr,
        [NODE_ASSIGN] = gen_assign,
        [NODE_POSTINC] = gen_postinc,
        [NODE_POSTDEC] = gen_postdec,
        [NODE_TERNARY] = gen_ternary,
    };
    if(n->type < sizeof(table)/sizeof(table[0]) && table[n->type])
        table[n->type](cg, n);
}

// ── Statement codegen functions ──

static void gen_var_decl(CodeGenerator* cg, ASTNode* n) {
    if(n->stc) {
        char mangled[512];
        snprintf(mangled, sizeof(mangled), "@%s.%s", cg->cur_func, n->sv);
        if(n->cc > 0 && n->c[0]->type == NODE_INT_LITERAL) {
            cg_add_global(cg, strdup(mangled), 0, n->c[0]->iv);
            return;
        }
        if(n->cc > 0 && n->c[0]->type == NODE_STRING_LITERAL) {
            int idx = cg_get_str(cg, n->c[0]->sv);
            cg_add_global(cg, strdup(mangled), 1, idx);
            return;
        }
        cg_add_global(cg, strdup(mangled), 0, 0);
        if(n->cc > 0) {
            CodeGenerator_genExpr(cg, n->c[0]);
            int gi = cg_find_global(cg, mangled);
            if(gi >= 0) estore_rax_rip(cg, gi);
        }
        return;
    }
    int stype = -1;
    if(n->sv2) { stype = find_struct_type(n->sv2); if(stype<0) { error(cg->ec, "unknown struct type '%s'", n->sv2); return; } }
    int vi = cg_add_var(cg, n->sv, n->mod, n->ts, n->iv, stype, n->ptr, n->usign);
    if(n->cc>0) {
        CodeGenerator_genExpr(cg, n->c[0]);
        int sz = cg->vars[vi].size;
        int off = cg->vars[vi].offset;
        if(stype>=0 || sz>2) emov_rbp_rax(cg, off, 8);
        else emov_rbp_rax(cg, off, sz);
    }
}
static void gen_ret(CodeGenerator* cg, ASTNode* n) {
    if(n->cc>0) CodeGenerator_genExpr(cg, n->c[0]); else exor_rax_rax(cg);
    emov_rsp_rbp(cg); epop_rbp(cg); eret(cg);
}
static void gen_if(CodeGenerator* cg, ASTNode* n) {
    int lelse = cg->label_counter++;
    int has_else = (n->cc > 2 && n->c[2]);
    int lend = has_else ? cg->label_counter++ : lelse;
    CodeGenerator_genExpr(cg, n->c[0]); ecmp_rax_0(cg); eje(cg, lelse);
    CodeGenerator_genBlock(cg, n->c[1]);
    if(has_else) ejmp(cg, lend);
    def_label(cg, lelse);
    if(has_else) {
        if(n->c[2]->type == NODE_IF) CodeGenerator_genStmt(cg, n->c[2]);
        else CodeGenerator_genBlock(cg, n->c[2]);
        def_label(cg, lend);
    }
}
static void gen_break(CodeGenerator* cg, ASTNode* n) {
    (void)n;
    if(cg->loop_depth <= 0) { error(cg->ec, "break outside loop");
}
    ejmp(cg, cg->loop_break[cg->loop_depth-1]);
}
static void gen_continue(CodeGenerator* cg, ASTNode* n) {
    (void)n;
    if(cg->loop_depth <= 0) { error(cg->ec, "continue outside loop");
}
    ejmp(cg, cg->loop_continue[cg->loop_depth-1]);
}
static void gen_while(CodeGenerator* cg, ASTNode* n) {
    int lstart = cg->label_counter++, lend = cg->label_counter++;
    int d = cg->loop_depth++;
    cg->loop_break[d] = lend; cg->loop_continue[d] = lstart;
    def_label(cg, lstart);
    CodeGenerator_genExpr(cg, n->c[0]); ecmp_rax_0(cg); eje(cg, lend);
    CodeGenerator_genBlock(cg, n->c[1]); ejmp(cg, lstart);
    def_label(cg, lend);
    cg->loop_depth--;
}
static void gen_for(CodeGenerator* cg, ASTNode* n) {
    int lstart = cg->label_counter++, lend = cg->label_counter++;
    int d = cg->loop_depth++;
    cg->loop_break[d] = lend; cg->loop_continue[d] = lstart;
    if(n->c[0] && n->c[0]->type == NODE_BLOCK)
        for(int i=0;i<n->c[0]->cc;i++) CodeGenerator_genStmt(cg, n->c[0]->c[i]);
    def_label(cg, lstart);
    if(n->c[1]) { CodeGenerator_genExpr(cg, n->c[1]); ecmp_rax_0(cg); eje(cg, lend); }
    CodeGenerator_genBlock(cg, n->c[3]);
    if(n->c[2] && n->c[2]->type == NODE_BLOCK)
        for(int i=0;i<n->c[2]->cc;i++) CodeGenerator_genStmt(cg, n->c[2]->c[i]);
    ejmp(cg, lstart);
    def_label(cg, lend);
    cg->loop_depth--;
}
static void gen_extern_decl(CodeGenerator* cg, ASTNode* n) { (void)cg; (void)n; }

static int find_or_add_dll(char* name) {
    for(int i=0;i<dll_import_count;i++) if(!strcmp(dll_imports[i].name, name)) return i;
    dll_imports[dll_import_count].name = name;
    dll_imports[dll_import_count].fcount = 0;
    return dll_import_count++;
}
static void gen_incdll(CodeGenerator* cg, ASTNode* n) {
    (void)cg;
    current_dll_idx = find_or_add_dll(n->sv);
}
static void gen_dllcall(CodeGenerator* cg, ASTNode* n) {
    if(current_dll_idx < 0 || current_dll_idx >= dll_import_count) {
        error(cg->ec, "dllcall without prior incdll"); return;
    }
    DllImport* di = &dll_imports[current_dll_idx];
    int fi = di->fcount;
    for(int i=0;i<di->fcount;i++) if(!strcmp(di->funcs[i], n->sv)) { fi = i; break; }
    if(fi == di->fcount) {
        if(fi >= MAX_IMPORTS_PER_DLL) { error(cg->ec, "too many imports in DLL '%s'", di->name); return; }
        di->funcs[fi] = strdup(n->sv);
        di->fcount++;
    }
    // compute total IAT slot across all DLLs
    int iat_slot = 0;
    for(int i=0;i<current_dll_idx;i++) iat_slot += dll_imports[i].fcount;
    iat_slot += fi;
    // emit push args (same as gen_fcall)
    int param_regs[] = {-1, 7, 6, 2, 1, 8, 9};
    if(n->cc > 1) {
        CodeGenerator_genExpr(cg, n->c[0]); epush_rax(cg);
        for(int i=1;i<n->cc && i<7;i++) {
            CodeGenerator_genExpr(cg, n->c[i]);
            emov_reg_rax(cg, param_regs[i]);
        }
        epop_rax(cg);
    } else if(n->cc > 0) {
        CodeGenerator_genExpr(cg, n->c[0]);
    }
    // emit FF 15 (call [rip+disp32]) with placeholder
    dll_fixups[dll_fixup_count].code_offset = cg->code_len;
    dll_fixups[dll_fixup_count].iat_slot = iat_slot;
    dll_fixup_count++;
    e1(cg, 0xFF); e1(cg, 0x15); e4(cg, 0);
}

static void gen_asm(CodeGenerator* cg, ASTNode* n) {
    char spath[1032], opath[1032], bpath[1032];
    static int asm_id = 0;
    int id = asm_id++;
    /* Parallel builds compile several HCSF files at once.  Include the PID so
     * two compiler processes never reuse the same temporary asm filenames. */
    long pid = (long)getpid();
    snprintf(spath, sizeof(spath), "/tmp/xcl_asm_%ld_%d.s", pid, id);
    snprintf(opath, sizeof(opath), "/tmp/xcl_asm_%ld_%d.o", pid, id);
    snprintf(bpath, sizeof(bpath), "/tmp/xcl_asm_%ld_%d.bin", pid, id);
    FILE* sf = fopen(spath, "w");
    if(!sf) { error(cg->ec, "cannot create temp asm file"); return; }
    fprintf(sf, ".intel_syntax noprefix\n.text\n%s\n", n->sv);
    fclose(sf);
    char cmd[3096];
    snprintf(cmd, sizeof(cmd), "as --64 -o %s %s 2>/dev/null", opath, spath);
    int r = system(cmd);
    if(r != 0) { error_at(cg->ec, n->line, n->col, "asm", "assembly failed:\n%s", n->sv); remove(spath); return; }
    snprintf(cmd, sizeof(cmd), "objcopy -O binary -j .text %s %s 2>/dev/null", opath, bpath);
    r = system(cmd);
    if(r != 0) { error(cg->ec, "objcopy failed"); remove(spath); remove(opath); return; }
    FILE* bf = fopen(bpath, "rb");
    if(!bf) { error(cg->ec, "cannot read asm output"); remove(spath); remove(opath); return; }
    fseek(bf, 0, SEEK_END);
    long len = ftell(bf);
    fseek(bf, 0, SEEK_SET);
    for(long i=0;i<len;i++) e1(cg, fgetc(bf));
    fclose(bf);
    remove(spath); remove(opath); remove(bpath);
}

// Dispatch table for statements
void CodeGenerator_genStmt(CodeGenerator* cg, ASTNode* n) {
    if(!n) return;
    static void (*const table[])(CodeGenerator*, ASTNode*) = {
        [NODE_VAR_DECL] = gen_var_decl,
        [NODE_RETURN] = gen_ret,
        [NODE_IF] = gen_if,
        [NODE_WHILE] = gen_while,
        [NODE_FOR] = gen_for,
        [NODE_BREAK] = gen_break,
        [NODE_CONTINUE] = gen_continue,
        [NODE_EXTERN_FN_DECL] = gen_extern_decl,
        [NODE_EXTERN_CALL] = gen_extern,
        [NODE_SYSOUT_CALL] = gen_sysout,
        [NODE_FUNC_CALL] = gen_fcall,
        [NODE_MODULE_CALL] = gen_mcall,
        [NODE_WRITE_CALL] = gen_write,
        [NODE_ASSIGN] = gen_assign,
        [NODE_POSTINC] = gen_postinc,
        [NODE_POSTDEC] = gen_postdec,
        [NODE_INCDLL] = gen_incdll,
        [NODE_DLLCALL] = gen_dllcall,
        [NODE_ASM] = gen_asm,
    };
    if(n->type < sizeof(table)/sizeof(table[0]) && table[n->type])
        table[n->type](cg, n);
}

void CodeGenerator_genBlock(CodeGenerator* cg, ASTNode* n) {
    if(!n || n->type!=NODE_BLOCK) return;
    int saved_vc = cg->vcount, saved_vo = cg->voffset;
    for(int i=0;i<n->cc;i++) CodeGenerator_genStmt(cg, n->c[i]);
    cg->vcount = saved_vc; cg->voffset = saved_vo;
}

void CodeGenerator_genFunc(CodeGenerator* cg, ASTNode* n) {
    cg->vcount=0; cg->voffset=0;
    char* name = n->sv;
    strcpy(cg->cur_func, name);
    int fi = cg_add_func(cg, name, n->stc, n->inl);
    def_label(cg, cg->funcs[fi].func_label);
    epush_rbp(cg); emov_rbp_rsp(cg); esub_rsp_i32(cg, 256);
    int param_regs[] = {0, 7, 6, 2, 1, 8, 9};
    ASTNode* params = n->c[0];
    if(params) for(int i=0;i<params->cc;i++) {
        ASTNode* p = params->c[i];
        if(!p->sv) continue;
        int stype = -1;
        if(p->sv2) { stype = find_struct_type(p->sv2); if(stype<0) { error(cg->ec, "unknown struct type '%s'", p->sv2); return; } }
        int vi = cg_add_var(cg, p->sv, p->mod, p->ts, 0, stype, p->ptr, p->usign);
        int sz = cg->vars[vi].size;
        if(i < 7) {
            emov_rbp_reg(cg, cg->vars[vi].offset, sz, param_regs[i]);
        } else {
            /// Eighth and later parameters arrive on the stack at [rbp+16].
            emov_rax_rbp(cg, 16 + (i - 7) * 8, sz, 0);
            emov_rbp_rax(cg, cg->vars[vi].offset, sz);
        }
    }
        if(!strcmp(name, "main") && !freestanding) {
        int has_none = 0;
        if(params) for(int i=0;i<params->cc;i++) { if(params->c[i]->ts == TOK_NONE) has_none = 1; }
        if(!has_none)
            fprintf(stderr, "%s%swarning%s: main() without *args: none may clobber first local variable\n", BLD, YEL, RST);
    }
    ASTNode* body = n->c[1];
    if(body && body->type==NODE_BLOCK) for(int i=0;i<body->cc;i++) CodeGenerator_genStmt(cg, body->c[i]);
    int last_was_ret = 0;
    int last_was_asm = 0;
    if(body && body->type==NODE_BLOCK && body->cc>0) {
        ASTNode* last = body->c[body->cc-1];
        if(last && last->type==NODE_RETURN) last_was_ret = 1;
        if(last && last->type==NODE_ASM) last_was_asm = 1;
    }
    if(!last_was_ret && !last_was_asm && n->ts != TOK_NONE && n->ts != TOK_EOF)
        error_at(cg->ec, n->line, n->col, "return", "function '%s' has non-void return type but no ret statement", name);
    emov_rsp_rbp(cg); epop_rbp(cg); eret(cg);
}

// ── File search / helpers ──

FILE* search_include(char* name, char* libdir, char* path_out, int path_sz) {
    snprintf(path_out, path_sz, "%s/%s", libdir, name);
    FILE* f = fopen(path_out, "r");
    if(!f) {
        char* home = getenv("HOME");
        if(home) { snprintf(path_out, path_sz, "%s/.local/lib/hcompile/%s", home, name); f = fopen(path_out, "r"); }
    }
    if(!f) { snprintf(path_out, path_sz, "/usr/local/lib/hcompile/%s", name); f = fopen(path_out, "r"); }
    return f;
}

void print_banner(void) {
    const char* R="\033[91m"; const char* O="\033[33m"; const char* Y="\033[93m";
    const char* G="\033[92m"; const char* C="\033[96m"; const char* B="\033[94m";
    const char* P="\033[95m"; const char* N="\033[0m";
    printf("\n");
    printf("%s _   _      _ _        ____                      _ _           %s\n", R, R);
    printf("%s| | | | ___| | | ___  / ___|___  _ __ ___  _ __ (_) | ___ _ __ %s\n", O, O);
    printf("%s| |_| |/ _ \\ | |/ _ \\| |   / _ \\| '_ ` _ \\| '_ \\| | |/ _ \\ '__|%s\n", Y, Y);
    printf("%s|  _  |  __/ | | (_) | |__| (_) | | | | | | |_) | | |  __/ |   %s\n", G, G);
    printf("%s|_| |_|\\___|_|_|\\___/ \\____\\___/|_| |_| |_| .__/|_|_|\\___|_|   %s\n", C, C);
    printf("%s                                          |_|                  %s\n", B, B);
    printf("%s                                                       v5.3%s\n\n", P, N);
}

void print_help(void) {
    print_banner();
    printf("Usage: hcompile [options] -f <input.hcsf> -o <output>\n\n");
    printf("Options:\n");
    printf("  -f <file>      Input .hcsf source file (required)\n");
    printf("  -o <output>    Output binary name (required)\n");
    printf("  --elf          Generate ELF64 executable (default)\n");
    printf("  --bin          Generate flat binary (use -T for origin)\n");
    printf("  --xec          Generate Woodpile XEC1 image (use -T for load address,\n");
    printf("                 default 0xA00000)\n");
    printf("  --pe32         Generate PE32 (32-bit) Windows executable\n");
    printf("  --pe64         Generate PE32+ (64-bit) Windows executable\n");
    printf("  -T <addr>      Origin address for --bin (required with --bin)\n");
    printf("  -P             Preprocess only (save .hcif intermediate)\n");
    printf("  -h, --help     Show this help\n\n");
    printf("Language: .hcsf (source), .hchf (header)\n");
    printf("Outputs: ELF64 or flat binary, .hcif (preprocessed)\n");
}

// ── Preprocessor: resolve `include "module"` into buffer ──
#define MAX_PREP_DEPTH 16

static char* read_file(char* path, long* out_sz) {
    FILE* f = fopen(path, "r"); if(!f) return NULL;
    fseek(f,0,SEEK_END); long sz = ftell(f); rewind(f);
    if(sz > MAX_SRC_SIZE) { fclose(f); return NULL; }
    char* buf = malloc(sz+1); fread(buf,1,sz,f); buf[sz]=0; fclose(f);
    if(out_sz) *out_sz = sz;
    return buf;
}

static char* prep_resolve(char* mod_name, char* libdir, char* path_out, int path_sz) {
    char full[512];
    if(!strchr(mod_name, '.')) snprintf(full, sizeof(full), "%s.hcsf", mod_name);
    else snprintf(full, sizeof(full), "%s", mod_name);
    char* home = getenv("HOME");
    char* localappdata = getenv("LOCALAPPDATA");
    snprintf(path_out, path_sz, "%s/%s", libdir, full);
    FILE* f = fopen(path_out, "r");
    if(!f && home) { snprintf(path_out, path_sz, "%s/.local/lib/hcompile/%s", home, full); f = fopen(path_out, "r"); }
    if(!f && localappdata) { snprintf(path_out, path_sz, "%s/hcompile/lib/%s", localappdata, full); f = fopen(path_out, "r"); }
    if(!f) { snprintf(path_out, path_sz, "/usr/local/lib/hcompile/%s", full); f = fopen(path_out, "r"); }
    if(f) { fclose(f); return path_out; }
    if(strchr(mod_name, '.')) return NULL;
    snprintf(path_out, path_sz, "%s/%s", libdir, mod_name);
    f = fopen(path_out, "r");
    if(!f && home) { snprintf(path_out, path_sz, "%s/.local/lib/hcompile/%s", home, mod_name); f = fopen(path_out, "r"); }
    if(!f && localappdata) { snprintf(path_out, path_sz, "%s/hcompile/lib/%s", localappdata, mod_name); f = fopen(path_out, "r"); }
    if(f) { fclose(f); return path_out; }
    return NULL;
}

static char* preprocess_source(char* src, char* libdir, int depth) {
    if(depth > MAX_PREP_DEPTH) return strdup(src);
    // first pass: count total size needed
    long total = 0;
    char* p = src;
    while(*p) {
        // skip whitespace before include
        char* ws = p;
        while(*ws == ' ' || *ws == '\t') ws++;
        if(strncmp(ws, "include", 7) == 0) {
            char c = ws[7];
            if(c == ' ' || c == '\t') {
                char* q = ws + 7;
                while(*q == ' ' || *q == '\t') q++;
                if(*q == '"') {
                    // extract module name
                    q++;
                    char mod[256]; int mi = 0;
                    while(*q && *q != '"' && mi < 255) mod[mi++] = *q++;
                    mod[mi] = 0;
                    if(*q == '"') {
                        char path[1024];
                        if(prep_resolve(mod, libdir, path, sizeof(path))) {
                            long mod_sz;
                            char* mod_buf = read_file(path, &mod_sz);
                            if(mod_buf) {
                                char* processed = preprocess_source(mod_buf, libdir, depth+1);
                                total += strlen(processed);
                                free(processed);
                                free(mod_buf);
                            }
                            // also include .hchf if it exists
                            { char xp[1032]; char xf = 0;
                            snprintf(xp, sizeof(xp), "%s/%s.hchf", libdir, mod);
                            FILE* xf2 = fopen(xp, "r");
                            if(!xf2) { char* h = getenv("HOME"); if(h) { snprintf(xp, sizeof(xp), "%s/.local/lib/hcompile/%s.hchf", h, mod); xf2 = fopen(xp, "r"); } }
                            if(!xf2) { snprintf(xp, sizeof(xp), "/usr/local/lib/hcompile/%s.hchf", mod); xf2 = fopen(xp, "r"); }
                            if(xf2) { fclose(xf2); xf = 1; }
                            if(xf) { long xs; char* xb = read_file(xp, &xs); if(xb) { char* xp2 = preprocess_source(xb, libdir, depth+1); total += strlen(xp2); free(xp2); free(xb); } }
                            }
                            // skip include line
                            p = ws; while(*p && *p != '\n') p++; if(*p == '\n') p++;
                            goto NEXT_INCLUDE;
                        }
                    }
                }
            }
        }
        total++;
        p++;
        continue;
    NEXT_INCLUDE:;
    }
    // build result
    char* out = malloc(total + 1);
    long pos = 0;
    p = src;
    while(*p) {
        char* ws = p;
        while(*ws == ' ' || *ws == '\t') ws++;
        if(strncmp(ws, "include", 7) == 0) {
            char c = ws[7];
            if(c == ' ' || c == '\t') {
                char* q = ws + 7;
                while(*q == ' ' || *q == '\t') q++;
                if(*q == '"') {
                    q++;
                    char mod[256]; int mi = 0;
                    while(*q && *q != '"' && mi < 255) mod[mi++] = *q++;
                    mod[mi] = 0;
                    if(*q == '"') {
                        char path[1024];
                        if(prep_resolve(mod, libdir, path, sizeof(path))) {
                            long mod_sz;
                            char* mod_buf = read_file(path, &mod_sz);
                            if(mod_buf) {
                                char* processed = preprocess_source(mod_buf, libdir, depth+1);
                                long plen = strlen(processed);
                                if(pos + plen <= total) { memcpy(out+pos, processed, plen); pos += plen; }
                                free(processed);
                                free(mod_buf);
                            }
                            // also include .hchf if it exists
                            { char xp[1032]; char xf = 0;
                            snprintf(xp, sizeof(xp), "%s/%s.hchf", libdir, mod);
                            FILE* xf2 = fopen(xp, "r");
                            if(!xf2) { char* h = getenv("HOME"); if(h) { snprintf(xp, sizeof(xp), "%s/.local/lib/hcompile/%s.hchf", h, mod); xf2 = fopen(xp, "r"); } }
                            if(!xf2) { snprintf(xp, sizeof(xp), "/usr/local/lib/hcompile/%s.hchf", mod); xf2 = fopen(xp, "r"); }
                            if(xf2) { fclose(xf2); xf = 1; }
                            if(xf) { long xs; char* xb = read_file(xp, &xs); if(xb) { char* xp2 = preprocess_source(xb, libdir, depth+1); long xpl = strlen(xp2); if(pos + xpl <= total) { memcpy(out+pos, xp2, xpl); pos += xpl; } free(xp2); free(xb); } }
                            }
                            p = ws; while(*p && *p != '\n') p++; if(*p == '\n') p++;
                            continue;
                        }
                    }
                }
            }
        }
        out[pos++] = *p++;
    }
    out[pos] = 0;
    return out;
}

int main(int argc, char** argv) {
    if(argc<2) { print_help(); return 1; }
    char* infile=NULL, *outfile=NULL;
    char* outfmt = "elf64";
    unsigned long long bin_origin = 0;
    int prep_only = 0;
    for(int i=1;i<argc;i++) {
        if(!strcmp(argv[i],"-h")||!strcmp(argv[i],"--help")){print_help();return 0;}
        if(!strcmp(argv[i],"-P")){prep_only=1;continue;}
        if(!strcmp(argv[i],"-m64")) continue;
        if(!strcmp(argv[i],"-o")&&i+1<argc){outfile=argv[++i];continue;}
        if(!strcmp(argv[i],"-f")&&i+1<argc){infile=argv[++i];continue;}
        if(!strcmp(argv[i],"-T")&&i+1<argc){bin_origin=strtoull(argv[++i],NULL,0);continue;}
        if(!strcmp(argv[i],"--bin")){outfmt="bin";continue;}
        if(!strcmp(argv[i],"--xec")){outfmt="xec";continue;}
        if(!strcmp(argv[i],"--elf")){outfmt="elf64";continue;}
        if(!strcmp(argv[i],"--pe32")){outfmt="pe32";continue;}
        if(!strcmp(argv[i],"--pe64")){outfmt="pe64";continue;}
        if(!strcmp(argv[i],"--freestand")){freestanding=1;continue;}
        if(argv[i][0]!='-'){infile=argv[i];continue;}
    }
    if(!infile||!outfile){print_help();return 1;}
    output_format = outfmt;
    ErrorCtx ec = {0};
    FILE* f=fopen(infile,"r"); if(!f){perror("open");return 1;};
    ec.filename = infile;
    fseek(f,0,SEEK_END); long fsz=ftell(f); rewind(f);
    if(fsz>MAX_SRC_SIZE){fprintf(stderr,"File too large\n");return 1;}
    char* buf=malloc(fsz+1); fread(buf,1,fsz,f); buf[fsz]=0; fclose(f);
    // Preprocess includes
    char selfpath[1024]; strncpy(selfpath, infile, sizeof(selfpath)-1);
    char* last2 = strrchr(selfpath, '/');
    if(last2) *last2 = 0; else strcpy(selfpath, ".");
    char* prep_buf = preprocess_source(buf, selfpath, 0);
    free(buf);
    ec.src = prep_buf;
    // If -P, save .hcif
    char xci_path[1024];
    if(prep_only) {
        snprintf(xci_path, sizeof(xci_path), "%s.hcif", outfile);
        FILE* xf = fopen(xci_path, "w");
        if(xf) { fwrite(prep_buf, 1, strlen(prep_buf), xf); fclose(xf); printf("=> %s\n", xci_path); }
        free(prep_buf);
        return 0;
    }
    TokenGenerator tg; TokenGenerator_init(&tg, prep_buf, &ec);
    NodeGenerator ng; ng.tg = &tg; ng.ns_prefix[0] = 0;
    strcpy(ng.libdir, selfpath);
    ASTNode* prog = NodeGenerator_parseProgram(&ng);
    CodeGenerator cg; CodeGenerator_init(&cg, NULL, &ec);
    if(ec.err_count == 0) for(int i=0;i<prog->cc;i++) {
        ASTNode* child = prog->c[i];
        if(child->type==NODE_EXTERN_FN_DECL||child->type==NODE_FN_DEF) {
            int fi = cg_add_func(&cg, child->sv, child->stc, child->inl);
            if(cg.funcs[fi].func_label < 0) cg.funcs[fi].func_label = cg.label_counter++;
            if(child->cc > 0 && child->c[0] && child->c[0]->type==NODE_PARAM)
                cg_set_func_params(&cg, fi, child->c[0]);
            if(child->sv2) cg.funcs[fi].asm_bytes = strdup(child->sv2);
        }
        if(child->type==NODE_VAR_DECL) {
            if(child->cc>0 && child->c[0]->type==NODE_STRING_LITERAL) {
                int idx = cg_get_str(&cg, child->c[0]->sv);
                cg_add_global(&cg, child->sv, 1, idx);
            } else if(child->cc>0 && child->c[0]->type==NODE_INT_LITERAL) {
                cg_add_global(&cg, child->sv, 0, child->c[0]->iv);
            } else {
                cg_add_global(&cg, child->sv, 0, 0);
            }
        }
        if(child->type==NODE_USE_NAMESPACE) { strcpy(cg.namespaces[cg.nscount], child->sv); cg.nscount++; }
        if(child->type==NODE_DEFINE) {
            char* raw = child->sv2;
            if(raw[0] == '"') {
                int l = strlen(raw);
                if(l >= 2 && raw[l-1] == '"') {
                    raw[l-1] = 0;
                    int idx = cg_get_str(&cg, raw + 1);
                    cg_add_def(&cg, child->sv, 1, idx, NULL);
                    raw[l-1] = '"';
                } else {
                    cg_add_def(&cg, child->sv, 0, 0, NULL);
                }
            } else {
                cg_add_def(&cg, child->sv, 0, eval_define_expr(raw, &cg), NULL);
            }
        }
    }
    int user_start = -1, user_main = -1;
    if(ec.err_count == 0) {
        for(int i=0;i<cg.fcount;i++) if(!strcmp(cg.funcs[i].name,"_start")) { user_start = i; break; }
        if(user_start < 0) for(int i=0;i<cg.fcount;i++) if(!strcmp(cg.funcs[i].name,"main")) { user_main = i; break; }
    }
    int entry_func = user_start >= 0 ? user_start : user_main;

    if(ec.err_count == 0) {
        if(!strcmp(outfmt, "bin") && !bin_origin && !freestanding) { fprintf(stderr,"Error: -T <origin> required for --bin\n"); ec.err_count++; }
        if(!strcmp(outfmt, "bin") && !bin_origin && freestanding) bin_origin = 0;
        if(!strcmp(outfmt, "xec") && !bin_origin) bin_origin = 0xA00000ULL;
        if(!strcmp(outfmt, "xec") && bin_origin > 0xFFFFFFFFULL) {
            fprintf(stderr,"Error: --xec load address must fit in 32 bits\n"); ec.err_count++;
        }
        if(user_start < 0 && entry_func >= 0 && !freestanding) {
            int start_lbl = cg.label_counter++;
            cg.funcs[cg.fcount].name = "_start"; cg.funcs[cg.fcount].is_static = 0; cg.funcs[cg.fcount].is_inline = 0;
            cg.funcs[cg.fcount].func_label = start_lbl; cg.fcount++;
            def_label(&cg, start_lbl);
            if(!strcmp(output_format, "xec")) {
                /* XEC calls entry(args) with RDI = xec_args_t*.  HCSF's first
                 * argument lives in RAX, so forward RDI there before calling
                 * main and return 0 to the loader. */
                e1(&cg,0x48);e1(&cg,0x89);e1(&cg,0xF8);  // mov rax, rdi
                ecall(&cg, cg.funcs[entry_func].func_label);
                e1(&cg,0x48);e1(&cg,0x31);e1(&cg,0xC0);  // xor eax, eax
                e1(&cg,0xC3);                            // ret
            } else if(output_format && output_format[0]=='p' && output_format[1]=='e') {
                // PE: just call entry and return; loader handles exit
                e1(&cg,0x48);e1(&cg,0x31);e1(&cg,0xC0);  // xor rax, rax (no args)
                ecall(&cg, cg.funcs[entry_func].func_label);
                // x64 PE: return (rax = main's return value), ExitProcess called by loader
                e1(&cg,0xC3);  // ret
            } else {
                e1(&cg,0x48);e1(&cg,0x89);e1(&cg,0xe0);  // mov rax, rsp   ; rax = ptr to [argc, argv[0], ..., null]
                ecall(&cg, cg.funcs[entry_func].func_label);
                emov_rdi_rax(&cg);
                emov_rax_i32(&cg, 60); esyscall(&cg);
            }
        }
        if(user_start < 0) for(int i=0;i<cg.fcount;i++) if(!strcmp(cg.funcs[i].name,"_start")) { user_start = i; break; }
    }

    if(ec.err_count == 0) for(int i=0;i<prog->cc;i++) {
        ASTNode* child = prog->c[i];
        if(child->type==NODE_FN_DEF)
            CodeGenerator_genFunc(&cg, child);
    }

    int start_offset = 0;
    if(ec.err_count == 0) {
        if(user_start >= 0 && cg.funcs[user_start].func_label >= 0) {
            start_offset = cg.labels[cg.funcs[user_start].func_label];
        } else if(entry_func >= 0 && cg.funcs[entry_func].func_label >= 0) {
            start_offset = cg.labels[cg.funcs[entry_func].func_label];
        }
        cg_emit_data(&cg);
        if(!strcmp(outfmt, "bin")) {
            write_bin(outfile, cg.code_buf, cg.code_len, bin_origin);
        } else if(!strcmp(outfmt, "xec")) {
            write_xec(outfile, cg.code_buf, cg.code_len, start_offset, bin_origin);
        } else if(!strcmp(outfmt, "pe32")) {
            write_pe(outfile, cg.code_buf, cg.code_len, start_offset, 0);
        } else if(!strcmp(outfmt, "pe64")) {
            write_pe(outfile, cg.code_buf, cg.code_len, start_offset, 1);
        } else {
            write_elf(outfile, cg.code_buf, cg.code_len, start_offset);
        }
        chmod(outfile, 0755);
        printf("=> %s\n",outfile);
    }
    if(ec.err_count > 0)
        fprintf(stderr, "\n%s%d error%s generated.%s\n", RED, ec.err_count, ec.err_count == 1 ? "" : "s", RST);
    free(cg.code_buf);
    return ec.err_count > 0;
}