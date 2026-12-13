// SysY parser (SysY-F, the integer subset used by this course).
//
// The rules follow the EBNF in docs/SysYLanguage.pdf.  Statements and the
// non-left-recursive expression rules carry alternative labels so that each
// alternative gets its own context class in the generated visitor.
//
// Generated with:  make antlr
parser grammar SysYParser;
options {
    tokenVocab = SysYLexer;
}

compUnit
    : (decl | funcDef)* EOF
    ;

decl
    : constDecl | varDecl
    ;

constDecl
    : CONST bType constDef (COMMA constDef)* SEMICOLON
    ;

bType
    : INT
    ;

constDef
    : IDENT (L_BRACKT constExp R_BRACKT)* ASSIGN constInitVal
    ;

constInitVal
    : constExp                                   # constInitExp
    | L_BRACE (constInitVal (COMMA constInitVal)*)? R_BRACE   # constInitList
    ;

varDecl
    : bType varDef (COMMA varDef)* SEMICOLON
    ;

varDef
    : IDENT (L_BRACKT constExp R_BRACKT)* (ASSIGN initVal)?
    ;

initVal
    : exp                                        # initExp
    | L_BRACE (initVal (COMMA initVal)*)? R_BRACE # initList
    ;

funcDef
    : funcType IDENT L_PAREN funcFParams? R_PAREN block
    ;

funcType
    : VOID | INT
    ;

funcFParams
    : funcFParam (COMMA funcFParam)*
    ;

funcFParam
    : bType IDENT (L_BRACKT R_BRACKT (L_BRACKT exp R_BRACKT)*)?
    ;

block
    : L_BRACE blockItem* R_BRACE
    ;

blockItem
    : decl | stmt
    ;

stmt
    : lVal ASSIGN exp SEMICOLON                        # assignStmt
    | exp? SEMICOLON                                   # exprStmt
    | block                                            # blockStmt
    | IF L_PAREN cond R_PAREN stmt (ELSE stmt)?        # ifStmt
    | WHILE L_PAREN cond R_PAREN stmt                  # whileStmt
    | BREAK SEMICOLON                                  # breakStmt
    | CONTINUE SEMICOLON                               # continueStmt
    | RETURN exp? SEMICOLON                            # returnStmt
    ;

// Include comparisons and short-circuit operators in parenthesized and
// value expressions as well as in the outer condition.
exp
    : lOrExp
    ;

cond
    : lOrExp
    ;

lVal
    : IDENT (L_BRACKT exp R_BRACKT)*
    ;

primaryExp
    : L_PAREN exp R_PAREN                             # parenExp
    | lVal                                            # lvalExp
    | number                                          # numberExp
    ;

number
    : INTEGER_CONST
    ;

unaryExp
    : primaryExp                                      # primaryUnary
    | IDENT L_PAREN funcRParams? R_PAREN              # callUnary
    | unaryOp unaryExp                                # unaryUnary
    ;

unaryOp
    : PLUS | MINUS | NOT
    ;

funcRParams
    : exp (COMMA exp)*
    ;

mulExp
    : unaryExp
    | mulExp (MUL | DIV | MOD) unaryExp
    ;

addExp
    : mulExp
    | addExp (PLUS | MINUS) mulExp
    ;

relExp
    : addExp
    | relExp (LT | GT | LE | GE) addExp
    ;

eqExp
    : relExp
    | eqExp (EQ | NEQ) relExp
    ;

lAndExp
    : eqExp
    | lAndExp AND eqExp
    ;

lOrExp
    : lAndExp
    | lOrExp OR lAndExp
    ;

constExp
    : addExp
    ;
