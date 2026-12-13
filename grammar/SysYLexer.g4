// SysY lexer (SysY-F, the integer subset used by this course).
//
// Generated with:  make antlr
lexer grammar SysYLexer;

// Keywords.
CONST    : 'const';
INT      : 'int';
VOID     : 'void';
IF       : 'if';
ELSE     : 'else';
WHILE    : 'while';
BREAK    : 'break';
CONTINUE : 'continue';
RETURN   : 'return';

// Operators.
PLUS  : '+';
MINUS : '-';
MUL   : '*';
DIV   : '/';
MOD   : '%';

ASSIGN : '=';

EQ  : '==';
NEQ : '!=';
LT  : '<';
GT  : '>';
LE  : '<=';
GE  : '>=';

NOT : '!';
AND : '&&';
OR  : '||';

// Punctuation.
L_PAREN  : '(';
R_PAREN  : ')';
L_BRACE  : '{';
R_BRACE  : '}';
L_BRACKT : '[';
R_BRACKT : ']';

COMMA     : ',';
SEMICOLON : ';';

// Identifiers: letter or underscore, then letters, digits, underscores.
IDENT : [_a-zA-Z] [0-9a-zA-Z_]*;

// Integer constants: hexadecimal, octal (a leading 0), or decimal.
// All integer suffixes are ignored (the language has no other types).
INTEGER_CONST
    : '0' [xX] [0-9a-fA-F]+
    | '0' [0-7]*
    | [1-9] [0-9]*
    ;

// Whitespace and comments are skipped.
WS                : [ \t\r\n\u000B\u000C]+ -> skip;
LINE_COMMENT      : '//' ~[\r\n]* -> skip;
MULTILINE_COMMENT : '/*' .*? '*/' -> skip;
