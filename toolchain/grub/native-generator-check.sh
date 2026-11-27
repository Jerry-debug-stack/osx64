#!/bin/sh
# Configure needs a lexer probe; the real parser/lexer were generated on host.
if [ "${1:-}" = --version ]; then
    echo 'flex 2.6.4'
    exit 0
fi
if [ "${1:-}" = conftest.l ]; then
    cat >lex.yy.c <<'EOF'
char *yytext;
int yylex(void) { return 0; }
int yywrap(void) { return 1; }
int main(void) { return 0; }
EOF
    exit 0
fi
echo 'GRUB tried to regenerate parser or lexer on osx64' >&2
exit 1
