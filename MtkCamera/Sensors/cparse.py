# SPDX-License-Identifier: GPL-2.0-only
"""Minimal C front end for the MediaTek imgsensor driver sources.

Comment stripping, a conditional preprocessor that keeps line numbers, a
tokenizer, a Pratt expression parser, a statement parser and a small
interpreter that runs driver functions and records the register writes and
delays they make.  Only what the imgsensor sensor drivers use is supported;
anything else raises GenError so nothing is silently guessed.
"""

import copy
import math
import re


class GenError(Exception):
    pass


class Unknown(Exception):
    """A value that is only known at run time on the device."""


UNK = object()  # stored value of something unknown


# ---------------------------------------------------------------- text ----

def read_source(path):
    raw = path.read_bytes()
    try:
        return raw.decode('utf-8'), 'utf-8'
    except UnicodeDecodeError:
        return raw.decode('gb18030'), 'gb18030'


def strip_comments(s):
    """Blank out comments, keeping every newline and column."""
    out = []
    i, n = 0, len(s)
    while i < n:
        c = s[i]
        if c == '/' and i + 1 < n and s[i + 1] == '/':
            j = s.find('\n', i)
            j = n if j < 0 else j
            out.append(' ' * (j - i))
            i = j
        elif c == '/' and i + 1 < n and s[i + 1] == '*':
            j = s.find('*/', i + 2)
            j = n if j < 0 else j + 2
            out.append(re.sub(r'[^\n]', ' ', s[i:j]))
            i = j
        elif c in '"\'':
            j = i + 1
            while j < n and s[j] != c and s[j] != '\n':
                j += 2 if s[j] == '\\' else 1
            out.append(s[i:j + 1])
            i = j + 1
        else:
            out.append(c)
            i += 1
    return ''.join(out)


# ----------------------------------------------------------- tokenizer ----

TOKEN_RE = re.compile(r'''
   (?P<nl>\n)
  |(?P<ws>[ \t\r\f\v]+|\\\n)
  |(?P<num>0[xX][0-9a-fA-F]+[uUlL]*|(?:\d+\.\d*|\.\d+)(?:[eE][+-]?\d+)?[fFlL]?|\d+[uUlL]*)
  |(?P<id>[A-Za-z_]\w*)
  |(?P<str>"(?:\\.|[^"\\\n])*")
  |(?P<chr>'(?:\\.|[^'\\\n])*')
  |(?P<op>\.\.\.|<<=|>>=|->|\+\+|--|<<|>>|<=|>=|==|!=|&&|\|\||\+=|-=|\*=|/=|%=|&=|\|=|\^=|[-+*/%&|^~!<>=?:;,.(){}\[\]#])
''', re.X)


class Tok:
    __slots__ = ('k', 'v', 'line')

    def __init__(self, k, v, line):
        self.k, self.v, self.line = k, v, line

    def __repr__(self):
        return '%s:%r@%d' % (self.k, self.v, self.line)


def tokenize(text, line0=1, where='?'):
    toks = []
    line = line0
    pos = 0
    n = len(text)
    while pos < n:
        m = TOKEN_RE.match(text, pos)
        if not m:
            raise GenError('%s:%d: cannot tokenize %r' % (where, line, text[pos:pos + 20]))
        k = m.lastgroup
        v = m.group(k)
        if k == 'nl':
            line += 1
        elif k == 'ws':
            line += v.count('\n')
        else:
            toks.append(Tok(k, v, line))
        pos = m.end()
    return toks


def parse_c_int(s):
    s2 = s.rstrip('uUlL')
    if re.match(r'^0[xX]', s2):
        return int(s2, 16)
    if re.match(r'^0[0-7]+$', s2):
        return int(s2, 8)
    if re.match(r'^\d+$', s2):
        return int(s2)
    return float(s.rstrip('fFlL'))


# -------------------------------------------------------- preprocessor ----

class Macro:
    def __init__(self, name, params, body, where):
        self.name, self.params, self.body, self.where = name, params, body, where


class Preprocessor:
    """#if/#ifdef/#elif/#else/#endif and object-like #define, line preserving."""

    def __init__(self, macros=None):
        self.macros = dict(macros or {})
        self.conditionals = []   # (file, line, directive text, taken)

    def define(self, name, body='1', where='build'):
        self.macros[name] = Macro(name, None, body, where)

    def eval_cond(self, expr, where):
        e = expr
        e = re.sub(r'\bdefined\s*\(\s*(\w+)\s*\)', lambda m: '1' if m.group(1) in self.macros else '0', e)
        e = re.sub(r'\bdefined\s+(\w+)', lambda m: '1' if m.group(1) in self.macros else '0', e)
        e = re.sub(r'\bIS_ENABLED\s*\(\s*(\w+)\s*\)', lambda m: '1' if m.group(1) in self.macros else '0', e)
        toks = tokenize(e, where=where)

        def lookup(name):
            seen = set()
            while name in self.macros and name not in seen:
                seen.add(name)
                mac = self.macros[name]
                if mac.params is not None:
                    raise GenError('%s: function-like macro %s in #if' % (where, name))
                body = mac.body.strip()
                if re.match(r'^[A-Za-z_]\w*$', body):
                    name = body
                    continue
                return evaluate(ExprParser(tokenize(body, where=where), where).parse_all(), ConstCtx(lookup))
            return 0     # undefined identifiers are 0 in #if
        return bool(evaluate(ExprParser(toks, where).parse_all(), ConstCtx(lookup)))

    def process(self, text, fname):
        """Return (active_text, conditionals) with inactive lines and all
        directives blanked; macros defined in active lines are recorded."""
        text = strip_comments(text)
        lines = text.split('\n')
        out = list(lines)
        stack = []   # [parent_active, any_taken]
        cur = True
        i = 0
        while i < len(lines):
            line = lines[i]
            full = line
            extra = 0
            while full.rstrip().endswith('\\') and i + extra + 1 < len(lines):
                extra += 1
                full = full.rstrip()[:-1] + ' ' + lines[i + extra]
            m = re.match(r'\s*#\s*(\w+)\s*(.*)$', full)
            if m:
                d, rest = m.group(1), m.group(2).strip()
                where = '%s:%d' % (fname, i + 1)
                if d in ('if', 'ifdef', 'ifndef'):
                    if not cur:
                        val = False
                    elif d == 'ifdef':
                        val = rest.split()[0] in self.macros
                    elif d == 'ifndef':
                        val = rest.split()[0] not in self.macros
                    else:
                        val = self.eval_cond(rest, where)
                    if cur:
                        self.conditionals.append((fname, i + 1, '#%s %s' % (d, rest), val))
                    stack.append([cur, val])
                    cur = cur and val
                elif d == 'elif':
                    parent, taken = stack[-1]
                    if parent and not taken:
                        val = self.eval_cond(rest, where)
                        self.conditionals.append((fname, i + 1, '#elif %s' % rest, val))
                    else:
                        val = False
                    stack[-1][1] = taken or val
                    cur = parent and val
                elif d == 'else':
                    parent, taken = stack[-1]
                    cur = parent and not taken
                    stack[-1][1] = True
                elif d == 'endif':
                    cur = stack.pop()[0]
                elif d == 'define' and cur:
                    mm = re.match(r'(\w+)(\([^)]*\))?\s*(.*)$', rest)
                    if mm:
                        params = None
                        if mm.group(2) is not None:
                            params = [p.strip() for p in mm.group(2)[1:-1].split(',') if p.strip()]
                        self.macros[mm.group(1)] = Macro(mm.group(1), params, mm.group(3).strip(), where)
                elif d == 'undef' and cur:
                    self.macros.pop(rest.split()[0], None)
                for k in range(extra + 1):
                    out[i + k] = ''
            else:
                if not cur:
                    out[i] = ''
            i += extra + 1
        if stack:
            raise GenError('%s: unbalanced #if' % fname)
        return '\n'.join(out)


# ------------------------------------------------------------ parser ----

BIN_PREC = {'*': 13, '/': 13, '%': 13, '+': 12, '-': 12, '<<': 11, '>>': 11,
            '<': 10, '<=': 10, '>': 10, '>=': 10, '==': 9, '!=': 9,
            '&': 8, '^': 7, '|': 6, '&&': 5, '||': 4}
ASSIGN_OPS = {'=', '+=', '-=', '*=', '/=', '%=', '&=', '|=', '^=', '<<=', '>>='}
TYPE_WORDS = {
    'char', 'short', 'int', 'long', 'unsigned', 'signed', 'float', 'double', 'void',
    'const', 'volatile', 'static', 'struct', 'enum', 'register',
    'kal_uint8', 'kal_uint16', 'kal_uint32', 'kal_int8', 'kal_int16', 'kal_int32', 'kal_bool',
    'UINT8', 'UINT16', 'UINT32', 'UINT64', 'INT8', 'INT16', 'INT32', 'INT64', 'BOOL',
    'MUINT8', 'MUINT16', 'MUINT32', 'MUINT64', 'MINT8', 'MINT16', 'MINT32', 'MINT64',
    'u8', 'u16', 'u32', 'u64', 's8', 's16', 's32', 's64', 'uintptr_t', 'size_t', 'bool',
}
TYPE_SIZES = {'char': 1, 'kal_uint8': 1, 'u8': 1, 'UINT8': 1, 'MUINT8': 1,
              'short': 2, 'kal_uint16': 2, 'u16': 2, 'UINT16': 2, 'MUINT16': 2, 'kal_int16': 2,
              'int': 4, 'kal_uint32': 4, 'u32': 4, 'UINT32': 4, 'MUINT32': 4, 'kal_int32': 4}


class ExprParser:
    def __init__(self, toks, where='?'):
        self.t = toks
        self.i = 0
        self.where = where

    def peek(self, k=0):
        j = self.i + k
        return self.t[j] if j < len(self.t) else None

    def at(self, v, k=0):
        t = self.peek(k)
        return t is not None and t.v == v and t.k in ('op', 'id')

    def take(self):
        t = self.peek()
        if t is None:
            raise GenError('%s: unexpected end of expression' % self.where)
        self.i += 1
        return t

    def expect(self, v):
        t = self.take()
        if t.v != v:
            raise GenError('%s:%d: expected %r, got %r' % (self.where, t.line, v, t.v))
        return t

    def parse_all(self):
        e = self.expr(1)
        if self.peek() is not None:
            raise GenError('%s:%d: trailing tokens %r' % (self.where, self.peek().line, self.t[self.i:self.i + 5]))
        return e

    def is_type_at(self, j):
        t = self.t[j] if j < len(self.t) else None
        if t is None or t.k != 'id' or t.v not in TYPE_WORDS:
            return False
        while j < len(self.t) and self.t[j].v != ')':
            t = self.t[j]
            if t.k == 'id' and (t.v in TYPE_WORDS or self.t[j - 1].v in ('struct', 'enum')):
                j += 1
                continue
            if t.v == '*':
                j += 1
                continue
            return False
        return j < len(self.t)

    def type_name(self):
        parts = []
        while not self.at(')'):
            parts.append(self.take().v)
        return ' '.join(parts)

    def expr(self, prec):
        left = self.unary()
        while True:
            t = self.peek()
            if t is None or t.k != 'op':
                return left
            op = t.v
            if op in BIN_PREC and BIN_PREC[op] >= prec:
                self.i += 1
                right = self.expr(BIN_PREC[op] + 1)
                left = ('binop', op, left, right)
            elif op == '?' and prec <= 3:
                self.i += 1
                a = self.expr(1)
                self.expect(':')
                b = self.expr(3)
                left = ('cond', left, a, b)
            elif op in ASSIGN_OPS and prec <= 2:
                self.i += 1
                right = self.expr(2)
                left = ('assign', op, left, right)
            elif op == ',' and prec <= 1:
                self.i += 1
                right = self.expr(2)
                left = ('comma', left, right)
            else:
                return left

    def unary(self):
        t = self.peek()
        if t is None:
            raise GenError('%s: missing operand' % self.where)
        if t.k == 'op' and t.v in ('-', '+', '!', '~', '*', '&'):
            self.i += 1
            return ('unop', t.v, self.unary())
        if t.k == 'op' and t.v in ('++', '--'):
            self.i += 1
            return ('preinc', t.v, self.unary())
        if t.k == 'op' and t.v == '(' and self.is_type_at(self.i + 1):
            self.i += 1
            ty = self.type_name()
            self.expect(')')
            return ('cast', ty, self.unary())
        if t.k == 'id' and t.v == 'sizeof':
            self.i += 1
            if self.at('(') and self.is_type_at(self.i + 1):
                self.i += 1
                ty = self.type_name()
                self.expect(')')
                return ('sizeof_type', ty)
            return ('sizeof', self.unary())
        return self.postfix(self.primary())

    def primary(self):
        t = self.take()
        if t.k == 'num':
            return ('num', parse_c_int(t.v), t.v)
        if t.k == 'id':
            return ('name', t.v, t.line)
        if t.k == 'str':
            s = t.v
            while self.peek() is not None and self.peek().k == 'str':
                s = s[:-1] + self.take().v[1:]
            return ('str', s)
        if t.k == 'chr':
            body = t.v[1:-1]
            return ('num', ord(body.encode().decode('unicode_escape')), t.v)
        if t.v == '(':
            e = self.expr(1)
            self.expect(')')
            return e
        if t.v == '{':
            raise GenError('%s:%d: brace initializer in expression' % (self.where, t.line))
        raise GenError('%s:%d: unexpected token %r' % (self.where, t.line, t.v))

    def postfix(self, node):
        while True:
            t = self.peek()
            if t is None or t.k != 'op':
                return node
            if t.v in ('.', '->'):
                self.i += 1
                f = self.take()
                if node[0] == 'name':
                    node = ('name', node[1] + '.' + f.v, node[2])
                else:
                    node = ('member', node, f.v)
            elif t.v == '(':
                self.i += 1
                args = []
                if not self.at(')'):
                    while True:
                        args.append(self.expr(2))
                        if self.at(','):
                            self.i += 1
                            continue
                        break
                self.expect(')')
                node = ('call', node, args, t.line)
            elif t.v == '[':
                self.i += 1
                idx = self.expr(1)
                self.expect(']')
                node = ('index', node, idx)
            elif t.v in ('++', '--'):
                self.i += 1
                node = ('postinc', t.v, node)
            else:
                return node


def c_div(a, b):
    if isinstance(a, float) or isinstance(b, float):
        return a / b
    q = abs(a) // abs(b)
    return q if (a >= 0) == (b >= 0) else -q


def c_mod(a, b):
    return a - b * c_div(a, b)


class ConstCtx:
    def __init__(self, lookup):
        self.lookup_fn = lookup

    def lookup(self, name):
        return self.lookup_fn(name)

    def call(self, fname, args):
        raise Unknown('call %s()' % fname)

    def sizeof(self, node):
        raise Unknown('sizeof')


def evaluate(node, ctx):
    k = node[0]
    if k == 'num':
        return node[1]
    if k == 'str':
        return node[1][1:-1]
    if k == 'name':
        v = ctx.lookup(node[1])
        if v is UNK:
            raise Unknown(node[1])
        return v
    if k == 'cast':
        v = evaluate(node[2], ctx)
        ty = node[1].replace('const', '').strip()
        if ty in TYPE_SIZES and isinstance(v, int) and '*' not in ty:
            bits = 8 * TYPE_SIZES[ty]
            v &= (1 << bits) - 1
        return v
    if k == 'unop':
        op = node[1]
        if op in ('*', '&'):
            raise Unknown('pointer')
        v = evaluate(node[2], ctx)
        return {'-': lambda x: -x, '+': lambda x: x, '!': lambda x: int(not x), '~': lambda x: ~x}[op](v)
    if k == 'binop':
        op = node[1]
        if op == '&&':
            return int(bool(evaluate(node[2], ctx)) and bool(evaluate(node[3], ctx)))
        if op == '||':
            return int(bool(evaluate(node[2], ctx)) or bool(evaluate(node[3], ctx)))
        a = evaluate(node[2], ctx)
        b = evaluate(node[3], ctx)
        if op == '/':
            return c_div(a, b)
        if op == '%':
            return c_mod(a, b)
        return {
            '*': lambda: a * b, '+': lambda: a + b, '-': lambda: a - b,
            '<<': lambda: a << b, '>>': lambda: a >> b,
            '<': lambda: int(a < b), '<=': lambda: int(a <= b), '>': lambda: int(a > b),
            '>=': lambda: int(a >= b), '==': lambda: int(a == b), '!=': lambda: int(a != b),
            '&': lambda: a & b, '^': lambda: a ^ b, '|': lambda: a | b,
        }[op]()
    if k == 'cond':
        return evaluate(node[2] if evaluate(node[1], ctx) else node[3], ctx)
    if k == 'call':
        f = node[1]
        if f[0] != 'name':
            raise Unknown('indirect call')
        return ctx.call(f[1], node[2])
    if k == 'sizeof':
        return ctx.sizeof(node[1])
    if k == 'sizeof_type':
        ty = node[1].replace('const', '').strip()
        if ty in TYPE_SIZES:
            return TYPE_SIZES[ty]
        raise Unknown('sizeof(%s)' % ty)
    if k == 'index':
        base = evaluate(node[1], ctx)
        idx = evaluate(node[2], ctx)
        if isinstance(base, list):
            return base[idx]
        raise Unknown('index')
    if k == 'comma':
        evaluate(node[1], ctx)
        return evaluate(node[2], ctx)
    raise Unknown('expression %s' % k)


def node_text(node):
    """Render an expression AST back to compact C (for notes)."""
    k = node[0]
    if k == 'num':
        return node[2]
    if k == 'str':
        return node[1]
    if k == 'name':
        return node[1]
    if k == 'cast':
        return '(%s)%s' % (node[1], node_text(node[2]))
    if k == 'unop':
        return node[1] + node_text(node[2])
    if k == 'binop':
        return '(%s %s %s)' % (node_text(node[2]), node[1], node_text(node[3]))
    if k == 'cond':
        return '(%s ? %s : %s)' % tuple(node_text(x) for x in node[1:])
    if k == 'call':
        return '%s(%s)' % (node_text(node[1]), ', '.join(node_text(a) for a in node[2]))
    if k == 'sizeof':
        return 'sizeof(%s)' % node_text(node[1])
    if k == 'sizeof_type':
        return 'sizeof(%s)' % node[1]
    if k == 'index':
        return '%s[%s]' % (node_text(node[1]), node_text(node[2]))
    if k == 'assign':
        return '%s %s %s' % (node_text(node[2]), node[1], node_text(node[3]))
    if k in ('postinc',):
        return node_text(node[2]) + node[1]
    if k == 'preinc':
        return node[1] + node_text(node[2])
    if k == 'member':
        return '%s.%s' % (node_text(node[1]), node[2])
    if k == 'comma':
        return '%s, %s' % (node_text(node[1]), node_text(node[2]))
    return '<%s>' % k


# ------------------------------------------------------ statements ----

class StmtParser:
    def __init__(self, toks, where):
        self.t = toks
        self.i = 0
        self.where = where

    def peek(self, k=0):
        j = self.i + k
        return self.t[j] if j < len(self.t) else None

    def at(self, v, k=0):
        t = self.peek(k)
        return t is not None and t.v == v and t.k in ('op', 'id')

    def take(self):
        t = self.t[self.i]
        self.i += 1
        return t

    def expect(self, v):
        t = self.take()
        if t.v != v:
            raise GenError('%s:%d: expected %r got %r' % (self.where, t.line, v, t.v))
        return t

    def until_matching(self, open_v, close_v):
        """Tokens up to the matching close (the opener was consumed)."""
        depth = 1
        start = self.i
        while True:
            t = self.take()
            if t.v == open_v and t.k == 'op':
                depth += 1
            elif t.v == close_v and t.k == 'op':
                depth -= 1
                if depth == 0:
                    return self.t[start:self.i - 1]

    def until_semicolon(self):
        start = self.i
        depth = 0
        while True:
            t = self.take()
            if t.k == 'op' and t.v in '([{':
                depth += 1
            elif t.k == 'op' and t.v in ')]}':
                depth -= 1
            elif t.v == ';' and depth == 0:
                return self.t[start:self.i - 1]

    def expr_of(self, toks):
        return ExprParser(toks, self.where).parse_all()

    def paren_expr(self):
        self.expect('(')
        return self.expr_of(self.until_matching('(', ')'))

    def block(self):
        stmts = []
        while self.peek() is not None:
            stmts.append(self.stmt())
        return stmts

    def is_decl(self):
        t0, t1, t2 = self.peek(), self.peek(1), self.peek(2)
        if t0.k != 'id':
            return False
        if t0.v in TYPE_WORDS:
            return True
        if t1 is not None and t1.k == 'id':
            return True
        if t1 is not None and t1.v == '*' and t2 is not None and t2.k == 'id':
            t3 = self.peek(3)
            return t3 is not None and t3.v in ('=', ';', ',', '[')
        return False

    def stmt(self):
        t = self.peek()
        line = t.line
        if t.v == '{' and t.k == 'op':
            self.take()
            inner = StmtParser(self.until_matching('{', '}'), self.where)
            return ('block', inner.block(), line)
        if t.v == ';':
            self.take()
            return ('empty', line)
        if t.k == 'id':
            if t.v == 'if':
                self.take()
                c = self.paren_expr()
                th = self.stmt()
                el = None
                if self.at('else'):
                    self.take()
                    el = self.stmt()
                return ('if', c, th, el, line)
            if t.v == 'switch':
                self.take()
                c = self.paren_expr()
                body = self.stmt()
                return ('switch', c, body, line)
            if t.v == 'case':
                self.take()
                start = self.i
                depth = 0
                while True:
                    tt = self.take()
                    if tt.v == '(':
                        depth += 1
                    elif tt.v == ')':
                        depth -= 1
                    elif tt.v == ':' and depth == 0:
                        break
                return ('case', self.expr_of(self.t[start:self.i - 1]), line)
            if t.v == 'default' and self.at(':', 1):
                self.take()
                self.take()
                return ('default', line)
            if t.v == 'while':
                self.take()
                c = self.paren_expr()
                return ('while', c, self.stmt(), line)
            if t.v == 'do':
                self.take()
                body = self.stmt()
                self.expect('while')
                c = self.paren_expr()
                self.expect(';')
                return ('do', body, c, line)
            if t.v == 'for':
                self.take()
                self.expect('(')
                self.until_matching('(', ')')
                return ('for', None, self.stmt(), line)
            if t.v == 'return':
                self.take()
                toks = self.until_semicolon()
                return ('return', self.expr_of(toks) if toks else None, line)
            if t.v == 'break':
                self.take()
                self.expect(';')
                return ('break', line)
            if t.v == 'continue':
                self.take()
                self.expect(';')
                return ('continue', line)
            if t.v == 'goto':
                raise GenError('%s:%d: goto not supported' % (self.where, line))
            if self.is_decl():
                return self.decl(line)
        toks = self.until_semicolon()
        return ('expr', self.expr_of(toks), line)

    def decl(self, line):
        toks = self.until_semicolon()
        # split declarators at top-level commas; the declared name is the
        # last identifier before '=' or '[' (type words come first)
        items = []
        cur = []
        depth = 0
        for t in toks:
            if t.v in '([{' and t.k == 'op':
                depth += 1
            elif t.v in ')]}' and t.k == 'op':
                depth -= 1
            if t.v == ',' and depth == 0:
                items.append(cur)
                cur = []
            else:
                cur.append(t)
        if cur:
            items.append(cur)
        decls = []
        for d in items:
            vals = [x.v for x in d]
            k = vals.index('=') if '=' in vals else len(d)
            head = d[:k]
            if '[' in [x.v for x in head]:
                head = head[:[x.v for x in head].index('[')]
            ids = [x for x in head if x.k == 'id']
            if not ids:
                raise GenError('%s:%d: cannot parse declaration' % (self.where, line))
            name = ids[-1].v
            init = None
            if k < len(d):
                rest = d[k + 1:]
                if rest and rest[0].v == '{':
                    init = ('brace',)
                else:
                    init = self.expr_of(rest)
            decls.append((name, init))
        return ('decl', decls, line)


# ------------------------------------------------- translation unit ----

class Function:
    def __init__(self, name, params, body_toks, name_line, start_line, end_line):
        self.name = name
        self.params = params
        self.body_toks = body_toks
        self.name_line = name_line
        self.start_line = start_line
        self.end_line = end_line
        self._stmts = None
        self.where = None

    def stmts(self):
        if self._stmts is None:
            self._stmts = StmtParser(self.body_toks, '%s:%s()' % (self.where, self.name)).block()
        return self._stmts


def scan_top_level(toks, where):
    """Find function definitions and brace initialisers at file scope."""
    funcs = {}
    inits = {}       # name -> (tokens inside braces, line, decl tokens)
    statics = {}     # simple scalar statics
    i = 0
    n = len(toks)
    decl_start = 0
    while i < n:
        t = toks[i]
        if t.v == ';' and t.k == 'op':
            decl = toks[decl_start:i]
            m = [x.v for x in decl]
            if m and m[0] == 'static' and '(' not in m and '{' not in m and '[' not in m:
                # static int x;  static int x = 3;
                if '=' in m:
                    k = m.index('=')
                    name = m[k - 1]
                    statics[name] = decl[k + 1:]
                elif decl[-1].k == 'id':
                    statics[decl[-1].v] = None
            i += 1
            decl_start = i
            continue
        if t.v == '{' and t.k == 'op':
            # what precedes?
            prev = toks[i - 1] if i else None
            j = i + 1
            depth = 1
            while depth:
                if toks[j].k == 'op' and toks[j].v == '{':
                    depth += 1
                elif toks[j].k == 'op' and toks[j].v == '}':
                    depth -= 1
                j += 1
            body = toks[i + 1:j - 1]
            decl = toks[decl_start:i]
            if prev is not None and prev.v == ')':
                # function definition: find the name before the matching '('
                k = i - 1
                depth = 0
                while True:
                    if toks[k].v == ')':
                        depth += 1
                    elif toks[k].v == '(':
                        depth -= 1
                        if depth == 0:
                            break
                    k -= 1
                name_tok = toks[k - 1]
                ptoks = toks[k + 1:i - 1]
                params = []
                cur = []
                for pt in ptoks + [Tok('op', ',', 0)]:
                    if pt.v == ',':
                        ids = [x.v for x in cur if x.k == 'id' and x.v not in TYPE_WORDS]
                        if cur and not (len(cur) == 1 and cur[0].v == 'void'):
                            params.append(ids[-1] if ids else None)
                        cur = []
                    else:
                        cur.append(pt)
                f = Function(name_tok.v, params, body, name_tok.line,
                             decl[0].line if decl else name_tok.line, toks[j - 1].line)
                f.where = where
                funcs[name_tok.v] = f
                i = j
                decl_start = i
                continue
            if prev is not None and prev.v == '=':
                k = i - 2
                while toks[k].v == ']' or (toks[k].k == 'num' and toks[k - 1].v == '[') or toks[k].v == '[':
                    k -= 1
                name = toks[k].v
                # skip to the terminating ';'
                inits[name] = (body, toks[i].line, decl, toks[j - 1].line)
                i = j
                continue
            # struct/enum definition: skip
            i = j
            continue
        i += 1
    return funcs, inits, statics


def parse_init_list(toks, where):
    """Parse the inside of a brace initialiser into nested dict/list of
    ('expr', node, text, line) leaves."""
    p = StmtParser(toks, where)

    def items():
        res_list = []
        res_dict = {}
        while p.peek() is not None and not p.at('}'):
            name = None
            if p.at('.') and p.peek(1) is not None and p.peek(1).k == 'id' and p.at('=', 2):
                p.take()
                name = p.take().v
                p.take()
            if p.at('{'):
                p.take()
                val = items()
                p.expect('}')
            else:
                start = p.i
                depth = 0
                while p.peek() is not None:
                    t = p.peek()
                    if t.v in ('(', '[') and t.k == 'op':
                        depth += 1
                    elif t.v in (')', ']') and t.k == 'op':
                        depth -= 1
                    elif depth == 0 and t.v in (',', '}') and t.k == 'op':
                        break
                    p.take()
                et = p.t[start:p.i]
                if not et:
                    raise GenError('%s: empty initialiser element' % where)
                val = ('expr', ExprParser(et, where).parse_all(), ' '.join(x.v for x in et), et[0].line)
            if name is None:
                res_list.append(val)
            else:
                res_dict[name] = val
            if p.at(','):
                p.take()
        if res_dict and res_list:
            res_dict['_list'] = res_list
            return res_dict
        return res_dict if res_dict else res_list
    out = items()
    if p.peek() is not None:
        raise GenError('%s: trailing tokens in initialiser' % where)
    return out


class Unit:
    """One preprocessed source file plus the headers it relies on."""

    def __init__(self, path, rel, pp, extra_headers=()):
        self.path = path
        self.rel = rel
        self.text, self.encoding = read_source(path)
        self.pp = pp
        for h in extra_headers:
            htext, _ = read_source(h)
            hactive = pp.process(htext, h.name)
            self._collect_enums(hactive, h.name)
        self.active = pp.process(self.text, path.name)
        self.lines = self.text.split('\n')
        self.toks = tokenize(self.active, where=path.name)
        self.funcs, self.inits, self.statics = scan_top_level(self.toks, path.name)
        self._collect_enums(self.active, path.name)

    enums = None

    def _collect_enums(self, active, where):
        if Unit.enums is None:
            Unit.enums = {}
        for m in re.finditer(r'\benum\s*(\w*)\s*\{([^{}]*)\}', active):
            val = -1
            for item in m.group(2).split(','):
                item = item.strip()
                if not item:
                    continue
                if '=' in item:
                    nm, ex = item.split('=', 1)
                    nm = nm.strip()
                    try:
                        val = evaluate(ExprParser(tokenize(ex, where=where), where).parse_all(),
                                       ConstCtx(self.const_lookup))
                    except Unknown:
                        continue
                else:
                    nm = item
                    val += 1
                Unit.enums[nm] = val

    def const_lookup(self, name, _seen=None):
        if name in Unit.enums:
            return Unit.enums[name]
        mac = self.pp.macros.get(name)
        if mac is not None and mac.params is None:
            _seen = set() if _seen is None else _seen
            if name in _seen:
                raise Unknown('recursive macro %s' % name)
            _seen.add(name)
            body = mac.body.strip()
            if not body:
                raise Unknown('empty macro %s' % name)
            node = ExprParser(tokenize(body, where=name), name).parse_all()
            return evaluate(node, ConstCtx(lambda n: self.const_lookup(n, _seen)))
        raise Unknown(name)

    def macro_chain(self, name):
        """Follow object-like macros that are a single identifier."""
        seen = [name]
        while name in self.pp.macros and self.pp.macros[name].params is None:
            body = self.pp.macros[name].body.strip()
            if not re.match(r'^[A-Za-z_]\w*$', body):
                break
            name = body
            seen.append(name)
        return seen

    def array(self, name):
        if name not in self.inits:
            raise GenError('%s: no array %s' % (self.rel, name))
        body, line, decl, endline = self.inits[name]
        vals = []
        for el in parse_init_list(body, '%s:%s' % (self.rel, name)):
            if el[0] != 'expr':
                raise GenError('%s: nested array %s' % (self.rel, name))
            vals.append((evaluate(el[1], ConstCtx(self.const_lookup)), el[3], el[2]))
        etype = [t.v for t in decl if t.k == 'id' and t.v in TYPE_SIZES]
        return vals, (etype[-1] if etype else None), line, endline

    def struct_init(self, name):
        body, line, decl, endline = self.inits[name]
        return parse_init_list(body, '%s:%s' % (self.rel, name))

    def func_text(self, name):
        f = self.funcs[name]
        return f.start_line, f.end_line, self.lines[f.start_line - 1:f.end_line]


# --------------------------------------------------------- interpreter ----

WRITE_FUNCS = {'write_cmos_sensor': None, 'write_cmos_sensor_8bit': None}
DELAY_FUNCS = {'mdelay': 1, 'msleep': 1, 'udelay': 0.001}
IGNORE_PREFIX = ('LOG_', 'pr_', 'printk', 'cam_pr', 'PK_', 'spin_lock', 'spin_unlock',
                 'mutex_lock', 'mutex_unlock', 'memset', 'memcpy')


class ReturnEx(Exception):
    def __init__(self, v):
        self.v = v


class BreakEx(Exception):
    pass


class ContinueEx(Exception):
    pass


class Interp:
    def __init__(self, unit, env, dry=False):
        self.u = unit
        self.env = env
        self.ops = []
        self.notes = []
        self.frames = []
        self.dry = dry

    # -- context protocol for evaluate()
    def lookup(self, name):
        root = name.split('.')[0]
        if self.frames:
            loc = self.frames[-1]['locals']
            if name in loc:
                return loc[name]
            if root in loc:
                raise Unknown(name)
        if name in self.env:
            return self.env[name]
        if root in self.env.get('__structs__', ()):
            return 0     # zero-initialised static
        return self.u.const_lookup(name)

    def call(self, fname, args):
        raise Unknown('call %s() in expression' % fname)

    def sizeof(self, node):
        if node[0] == 'name' and node[1] in self.u.inits:
            vals, et, _, _ = self.u.array(node[1])
            return len(vals) * TYPE_SIZES[et]
        raise Unknown('sizeof')

    def ev(self, node):
        return evaluate(node, self)

    def assign(self, name, v):
        root = name.split('.')[0]
        if self.frames and (name in self.frames[-1]['locals'] or root in self.frames[-1]['locals']):
            self.frames[-1]['locals'][name] = v
        else:
            self.env[name] = v

    def stack(self):
        return [f['name'] for f in self.frames]

    def op(self, d):
        d['stack'] = self.stack()
        self.ops.append(d)

    # -- running
    def run(self, fname, args):
        f = self.u.funcs.get(fname)
        if f is None:
            raise GenError('%s: no function %s' % (self.u.rel, fname))
        loc = {}
        for i, p in enumerate(f.params):
            if p is not None:
                loc[p] = args[i] if i < len(args) else UNK
        self.frames.append({'name': fname, 'locals': loc, 'func': f})
        try:
            self.exec_list(f.stmts())
            ret = None
        except ReturnEx as r:
            ret = r.v
        finally:
            self.frames.pop()
        return ret

    def exec_list(self, stmts):
        """Execute a statement list that may contain case/default labels."""
        for s in stmts:
            self.exec(s)

    def exec(self, s):
        k = s[0]
        if k == 'block':
            self.exec_list(s[1])
        elif k == 'empty':
            pass
        elif k == 'expr':
            self.exec_expr(s[1], s[2])
        elif k == 'decl':
            for name, init in s[1]:
                if init is None or init == ('brace',):
                    v = 0 if init is None else UNK
                else:
                    try:
                        v = self.ev(init)
                    except Unknown:
                        v = UNK
                self.frames[-1]['locals'][name] = v
        elif k == 'if':
            try:
                c = self.ev(s[1])
            except Unknown as e:
                self.unknown_branch(s, e)
                return
            if c:
                self.exec(s[2])
            elif s[3] is not None:
                self.exec(s[3])
        elif k == 'switch':
            v = self.ev(s[1])
            body = s[2][1] if s[2][0] == 'block' else [s[2]]
            start = None
            for idx, st in enumerate(body):
                if st[0] == 'case' and self.ev(st[1]) == v:
                    start = idx
                    break
            if start is None:
                for idx, st in enumerate(body):
                    if st[0] == 'default':
                        start = idx
                        break
            if start is None:
                return
            try:
                for st in body[start:]:
                    if st[0] in ('case', 'default'):
                        continue
                    self.exec(st)
            except BreakEx:
                pass
        elif k in ('case', 'default'):
            pass
        elif k in ('while', 'do', 'for'):
            # Loops in the functions run here are the sensor ID probes.
            # They are not executed: the probe is assumed to find the ID at
            # the first address, as on a working board.
            body = s[2] if k in ('while', 'for') else s[1]
            hits = self.static_effects(body)
            assumed = self.assume_probe(body)
            self.op({'k': 'LOOP', 'line': s[-1], 'effects': hits, 'assumed': assumed})
        elif k == 'return':
            v = None
            if s[1] is not None:
                try:
                    v = self.ev(s[1])
                except Unknown:
                    v = UNK
            raise ReturnEx(v)
        elif k == 'break':
            raise BreakEx()
        elif k == 'continue':
            raise ContinueEx()
        else:
            raise GenError('statement %s' % k)

    def static_effects(self, stmt):
        """Names of writing/delaying calls inside a skipped loop."""
        found = []

        def walk(x):
            if isinstance(x, tuple):
                if x and x[0] == 'call' and x[1][0] == 'name':
                    n = x[1][1]
                    if n in WRITE_FUNCS or n in DELAY_FUNCS or n.endswith('table_write_cmos_sensor'):
                        found.append('%s@%d' % (n, x[3]))
                for y in x:
                    walk(y)
            elif isinstance(x, list):
                for y in x:
                    walk(y)
        walk(stmt)
        return found

    def assume_probe(self, stmt):
        """Give the variables a skipped ID-probe loop assigns from a sensor
        read the expected sensor ID, and the write id the first table entry."""
        assumed = {}

        def reads(x):
            if isinstance(x, tuple):
                if x and x[0] == 'call' and x[1][0] == 'name' and \
                        x[1][1] in ('return_sensor_id', 'read_cmos_sensor'):
                    return True
                return any(reads(y) for y in x)
            if isinstance(x, list):
                return any(reads(y) for y in x)
            return False

        def walk(x):
            if isinstance(x, tuple):
                if x and x[0] == 'assign' and x[2][0] == 'name' and reads(x[3]):
                    assumed[x[2][1]] = self.env['imgsensor_info.sensor_id']
                elif x and x[0] == 'assign' and x[2][0] == 'name' and x[2][1] == 'imgsensor.i2c_write_id':
                    assumed['imgsensor.i2c_write_id'] = self.env['imgsensor_info.i2c_addr_table'][0]
                for y in x:
                    walk(y)
            elif isinstance(x, list):
                for y in x:
                    walk(y)
        walk(stmt)
        for k, v in assumed.items():
            self.assign(k, v)
        return assumed

    def unknown_branch(self, s, e):
        """Run-time condition (e.g. a register read): allowed only when no
        branch has an effect."""
        for br in (s[2], s[3]):
            if br is None:
                continue
            sub = Interp(self.u, copy.deepcopy(self.env), dry=True)
            sub.frames = [dict(f, locals=dict(f['locals'])) for f in self.frames]
            try:
                sub.exec(br)
                effect = [o for o in sub.ops if o['k'] in ('W', 'D', 'RMW', 'X')]
            except GenError:
                effect = True    # the branch writes run-time values
            if effect:
                raise GenError('%s:%d: condition %s depends on run time (%s) and a branch writes registers'
                               % (self.u.rel, s[4], node_text(s[1]), e))
        self.notes.append('%s:%d: run-time condition `%s` only selects log messages; ignored'
                          % (self.u.rel, s[4], node_text(s[1])))

    def exec_expr(self, node, line):
        k = node[0]
        if k == 'call':
            self.do_call(node)
        elif k == 'assign':
            lhs = node[2]
            if lhs[0] != 'name':
                return
            try:
                v = self.ev(node[3])
                if node[1] != '=':
                    cur = self.lookup(lhs[1])
                    v = evaluate(('binop', node[1][:-1], ('num', cur, str(cur)), ('num', v, str(v))), self)
            except Unknown:
                v = UNK
            self.assign(lhs[1], v)
        elif k in ('postinc', 'preinc'):
            tgt = node[2]
            if tgt[0] == 'name':
                try:
                    cur = self.lookup(tgt[1])
                    self.assign(tgt[1], cur + (1 if node[1] == '++' else -1))
                except Unknown:
                    self.assign(tgt[1], UNK)
        elif k == 'name':
            mac = self.u.pp.macros.get(node[1])
            if mac is not None and re.match(r'^(LOG_|pr_|printk)', mac.body):
                return
            raise GenError('%s:%d: bare identifier statement %s' % (self.u.rel, line, node[1]))
        elif k == 'comma':
            self.exec_expr(node[1], line)
            self.exec_expr(node[2], line)
        else:
            pass

    def do_call(self, node):
        fname = node[1][1] if node[1][0] == 'name' else None
        args = node[2]
        line = node[3]
        if fname is None:
            raise GenError('%s:%d: indirect call' % (self.u.rel, line))
        if fname.startswith(IGNORE_PREFIX):
            return
        if fname in WRITE_FUNCS:
            a = self.ev(args[0])
            rmw = match_rmw(args[1])
            if rmw is not None:
                ra = self.ev(rmw[0])
                if ra != a:
                    raise GenError('%s:%d: RMW of a different register' % (self.u.rel, line))
                self.op({'k': 'RMW', 'a': a, 'and': self.ev(rmw[1]), 'or': self.ev(rmw[2]),
                         'line': line, 'call': fname, 'text': node_text(node)})
                return
            try:
                v = self.ev(args[1])
            except Unknown as e:
                raise GenError('%s:%d: write value %s is run-time (%s)' % (self.u.rel, line, node_text(args[1]), e))
            self.op({'k': 'W', 'a': a, 'v': v, 'line': line, 'call': fname})
            return
        if fname in DELAY_FUNCS:
            n = self.ev(args[0])
            ms = n * DELAY_FUNCS[fname]
            self.op({'k': 'D', 'ms': int(math.ceil(ms)), 'raw': '%s(%s)' % (fname, n), 'line': line})
            return
        if fname in ('usleep_range',):
            raise GenError('%s:%d: usleep_range in a register sequence' % (self.u.rel, line))
        if fname.endswith('table_write_cmos_sensor'):
            arr = args[0]
            if arr[0] == 'cast':
                arr = arr[2]
            if arr[0] != 'name':
                raise GenError('%s:%d: table write of a non-array' % (self.u.rel, line))
            vals, et, aline, aend = self.u.array(arr[1])
            count = self.ev(args[1])
            if count != len(vals):
                self.notes.append('%s:%d: %s writes %d of %d elements of %s'
                                  % (self.u.rel, line, fname, count, len(vals), arr[1]))
            if count % 2:
                raise GenError('%s:%d: odd element count' % (self.u.rel, line))
            self.frames.append({'name': '%s[%s]' % (fname, arr[1]), 'locals': {}})
            try:
                for i in range(0, count, 2):
                    self.op({'k': 'W', 'a': vals[i][0], 'v': vals[i + 1][0], 'line': vals[i][1],
                             'vline': vals[i + 1][1], 'call': fname, 'array': arr[1],
                             'text': '%s, %s' % (vals[i][2], vals[i + 1][2])})
            finally:
                self.frames.pop()
            return
        if fname in self.u.funcs:
            argv = []
            for a in args:
                try:
                    argv.append(self.ev(a))
                except Unknown:
                    argv.append(UNK)
            self.op({'k': 'CALL', 'name': fname, 'line': line,
                     'args': [node_text(a) for a in args]})
            self.run(fname, argv)
            return
        if fname in ('read_cmos_sensor',):
            return
        # not defined in this unit: an opaque procedural step
        self.op({'k': 'X', 'name': fname, 'line': line, 'text': node_text(node)})


def match_rmw(node):
    """((read_cmos_sensor(A) & M) | V) -> (A, M, V)"""
    while node[0] == 'cast':
        node = node[2]
    if node[0] == 'binop' and node[1] == '|':
        left = node[2]
        while left[0] == 'cast':
            left = left[2]
        if left[0] == 'binop' and left[1] == '&':
            rd = left[2]
            while rd[0] == 'cast':
                rd = rd[2]
            if rd[0] == 'call' and rd[1][0] == 'name' and rd[1][1] == 'read_cmos_sensor':
                return rd[2][0], left[3], node[3]
    found = []

    def walk(x):
        if isinstance(x, tuple):
            if x and x[0] == 'call' and x[1][0] == 'name' and x[1][1] == 'read_cmos_sensor':
                found.append(x)
            for y in x:
                walk(y)
    walk(node)
    if found:
        raise GenError('unsupported read-dependent write %s' % node_text(node))
    return None
