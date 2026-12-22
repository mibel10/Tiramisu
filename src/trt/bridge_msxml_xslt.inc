// tiramisu/src/trt/bridge_msxml_xslt.inc
// Included by bridge_msxml.cpp inside its anonymous namespace (not a
// standalone TU). XSLT 1.0 engine over the bridge DOM tree.
// ---- XSLT 1.0 engine (transformNode / transformNodeToObject /
// IXSLTemplate+IXSLProcessor) ----
// Real core subset, never fake success: unsupported instructions,
// functions, axes, extension elements/functions and external resources
// fail the whole transform with a named error (logged + parseError on
// the stylesheet/source document + E_FAIL), never partial output.
// Implemented: xsl:stylesheet/transform + simplified (literal result)
// stylesheets, template match (patterns incl. /, //, predicates, modes,
// priorities, import precedence via xsl:import/xsl:include from the VFS),
// apply-templates/apply-imports/call-template, for-each, if/choose,
// variable/param/with-param (incl. result-tree fragments and
// msxsl:node-set()/exsl node-set()), value-of, copy/copy-of,
// element/attribute/text/comment/processing-instruction constructors,
// attribute value templates, attribute-sets, sort (text/number,
// ascending/descending), number (value + level single/any/multiple),
// key()/generate-id()/document() (VFS-local only, no network), message,
// fallback inside extension elements, output method xml/html/text with
// indent/encoding/omit-xml-declaration/doctype/cdata-section-elements,
// and an XPath 1.0 expression evaluator (all axes except namespace::,
// predicates, union, arithmetic/comparison, core function library).
// Parked named: xsl:decimal-format named formats in format-number(),
// xsl:namespace-alias, script/extension functions (msxsl:script,
// addObject), DTD ID typing (id() returns empty, per XPath without DTD),
// namespace axis + namespace-node copying (namespaces are not resolved
// in this DOM; prefixes are literal, namespace-uri() resolves xmlns
// declarations lexically), xsl:sort lang collation (byte/codepoint order).
bool read_guest_file(const std::string& utf8_path, std::string* bytes,
                     std::string* err);  // defined with load()/save() below

struct XsltError {
  std::string msg;
};
[[noreturn]] void xslt_fail(const std::string& m) { throw XsltError{m}; }

std::string xslt_local(const std::string& qname) {
  size_t c = qname.find(':');
  return c == std::string::npos ? qname : qname.substr(c + 1);
}
std::string xslt_prefix(const std::string& qname) {
  size_t c = qname.find(':');
  return c == std::string::npos ? std::string() : qname.substr(0, c);
}
bool xslt_is_ws_text(const std::string& s) {
  for (char c : s)
    if (c != ' ' && c != '\t' && c != '\r' && c != '\n') return false;
  return true;
}
std::string xslt_string_value(const NodeRef& r) {
  if (r.is_attr) return attr_value(r);
  if (!r.node) return std::string();
  if (r.node->type == NODE_TEXT || r.node->type == NODE_CDATA ||
      r.node->type == NODE_COMMENT || r.node->type == NODE_PI)
    return r.node->value;
  std::string s;
  collect_text(*r.node, &s);
  return s;
}
double xslt_to_number_str(const std::string& s_in) {
  std::string s = trim(s_in);
  if (s.empty()) return NAN;
  char* endp = nullptr;
  double v = strtod(s.c_str(), &endp);
  if (!endp || *endp) return NAN;
  return v;
}
std::string xslt_number_to_string(double v) {
  if (std::isnan(v)) return "NaN";
  if (std::isinf(v)) return v > 0 ? "Infinity" : "-Infinity";
  if (v == 0) return "0";
  if (v == std::floor(v) && std::fabs(v) < 1e15) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%.0f", v);
    return buf;
  }
  char buf[64];
  snprintf(buf, sizeof(buf), "%.15g", v);
  std::string s = buf;
  // XPath 1.0 string(number) never uses exponent notation.
  size_t e = s.find_first_of("eE");
  if (e != std::string::npos) {
    snprintf(buf, sizeof(buf), "%.10f", v);
    s = buf;
    while (!s.empty() && s.back() == '0') s.pop_back();
    if (!s.empty() && s.back() == '.') s.pop_back();
  }
  return s;
}

struct XsltValue {
  enum Type { NODESET, STRING, NUMBER, BOOL, RTF } type = STRING;
  std::vector<NodeRef> nodes;
  std::string str;
  double num = 0;
  bool boolean = false;
  std::shared_ptr<XmlNode> rtf;  // fragment root (children = result)
  static XsltValue make_string(const std::string& s) {
    XsltValue v;
    v.type = STRING;
    v.str = s;
    return v;
  }
  static XsltValue make_number(double n) {
    XsltValue v;
    v.type = NUMBER;
    v.num = n;
    return v;
  }
  static XsltValue make_bool(bool b) {
    XsltValue v;
    v.type = BOOL;
    v.boolean = b;
    return v;
  }
  static XsltValue make_nodes(std::vector<NodeRef> n) {
    XsltValue v;
    v.type = NODESET;
    v.nodes = std::move(n);
    return v;
  }
};
bool xslt_to_bool(const XsltValue& v) {
  switch (v.type) {
    case XsltValue::BOOL: return v.boolean;
    case XsltValue::NUMBER: return v.num != 0 && !std::isnan(v.num);
    case XsltValue::STRING: return !v.str.empty();
    case XsltValue::NODESET: return !v.nodes.empty();
    case XsltValue::RTF: return true;
  }
  return false;
}
std::string xslt_to_string(const XsltValue& v) {
  switch (v.type) {
    case XsltValue::STRING: return v.str;
    case XsltValue::NUMBER: return xslt_number_to_string(v.num);
    case XsltValue::BOOL: return v.boolean ? "true" : "false";
    case XsltValue::NODESET:
      return v.nodes.empty() ? std::string()
                             : xslt_string_value(v.nodes.front());
    case XsltValue::RTF: {
      std::string s;
      if (v.rtf)
        for (auto& c : v.rtf->children) collect_text(*c, &s);
      return s;
    }
  }
  return std::string();
}
double xslt_to_number(const XsltValue& v) {
  if (v.type == XsltValue::NUMBER) return v.num;
  if (v.type == XsltValue::BOOL) return v.boolean ? 1 : 0;
  return xslt_to_number_str(xslt_to_string(v));
}
const char* xslt_type_name(XsltValue::Type t) {
  switch (t) {
    case XsltValue::NODESET: return "node-set";
    case XsltValue::STRING: return "string";
    case XsltValue::NUMBER: return "number";
    case XsltValue::BOOL: return "boolean";
    case XsltValue::RTF: return "result-tree-fragment";
  }
  return "?";
}

// ---- XPath 1.0 expression AST + parser ----
struct Expr;
struct XStep {
  std::string axis = "child";
  int test_kind = 0;  // 0 name, 1 *, 2 prefix:*, 3 node(), 4 text(),
                      // 5 comment(), 6 processing-instruction(),
                      // 7 processing-instruction('name')
  std::string test;
  std::vector<std::shared_ptr<Expr>> preds;
};
struct Expr {
  enum Kind {
    LIT_STR, LIT_NUM, VAR, FUNC, OR, AND, EQ, NE, LT, LE, GT, GE,
    ADD, SUB, MUL, DIV, MOD, NEG, UNION, PATH, FILTER
  } kind = LIT_STR;
  std::string text;  // literal / variable / function name
  double num = 0;
  std::vector<std::shared_ptr<Expr>> kids;
  bool absolute = false;              // PATH
  bool descendant_first = false;      // PATH: leading //
  std::vector<XStep> steps;           // PATH / FILTER tail steps
  std::vector<std::shared_ptr<Expr>> preds;  // FILTER predicates
};
using ExprPtr = std::shared_ptr<Expr>;
ExprPtr expr_make(Expr::Kind k) {
  auto e = std::make_shared<Expr>();
  e->kind = k;
  return e;
}

struct XParser {
  std::string s;
  size_t i = 0;
  explicit XParser(const std::string& expr) : s(expr) {}
  void ws() {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' ||
                            s[i] == '\n'))
      ++i;
  }
  bool eof() {
    ws();
    return i >= s.size();
  }
  bool peek(const char* p) {
    ws();
    size_t n = strlen(p);
    return i + n <= s.size() && s.compare(i, n, p) == 0;
  }
  bool eat(const char* p) {
    if (!peek(p)) return false;
    i += strlen(p);
    return true;
  }
  [[noreturn]] void fail(const std::string& what) {
    xslt_fail("XPath syntax error in '" + s + "': " + what + " at offset " +
              std::to_string(i));
  }
  static bool name_start_c(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' ||
           (u8)c >= 0x80;
  }
  static bool name_char_c(char c) {
    return name_start_c(c) || (c >= '0' && c <= '9') || c == '-' ||
           c == '.';
  }
  // QName: NCName (':' NCName)?  -- ':' not consumed when part of '::'
  bool parse_qname(std::string* out) {
    ws();
    if (i >= s.size() || !name_start_c(s[i])) return false;
    size_t start = i++;
    while (i < s.size() && name_char_c(s[i])) ++i;
    if (i < s.size() && s[i] == ':' && i + 1 < s.size() &&
        name_start_c(s[i + 1])) {
      ++i;
      while (i < s.size() && name_char_c(s[i])) ++i;
    }
    *out = s.substr(start, i - start);
    return true;
  }
  bool peek_word(const char* w) {
    ws();
    size_t n = strlen(w);
    if (i + n > s.size() || s.compare(i, n, w) != 0) return false;
    size_t j = i + n;
    return j >= s.size() || !name_char_c(s[j]);
  }
  bool eat_word(const char* w) {
    if (!peek_word(w)) return false;
    i += strlen(w);
    return true;
  }

  ExprPtr parse() {
    ExprPtr e = parse_or();
    if (!eof()) fail("trailing characters");
    return e;
  }
  ExprPtr parse_or() {
    ExprPtr l = parse_and();
    while (eat_word("or")) {
      ExprPtr e = expr_make(Expr::OR);
      e->kids = {l, parse_and()};
      l = e;
    }
    return l;
  }
  ExprPtr parse_and() {
    ExprPtr l = parse_equality();
    while (eat_word("and")) {
      ExprPtr e = expr_make(Expr::AND);
      e->kids = {l, parse_equality()};
      l = e;
    }
    return l;
  }
  ExprPtr parse_equality() {
    ExprPtr l = parse_relational();
    for (;;) {
      Expr::Kind k;
      if (eat("!=")) k = Expr::NE;
      else if (eat("=")) k = Expr::EQ;
      else break;
      ExprPtr e = expr_make(k);
      e->kids = {l, parse_relational()};
      l = e;
    }
    return l;
  }
  ExprPtr parse_relational() {
    ExprPtr l = parse_additive();
    for (;;) {
      Expr::Kind k;
      if (eat("<=")) k = Expr::LE;
      else if (eat(">=")) k = Expr::GE;
      else if (eat("<")) k = Expr::LT;
      else if (eat(">")) k = Expr::GT;
      else break;
      ExprPtr e = expr_make(k);
      e->kids = {l, parse_additive()};
      l = e;
    }
    return l;
  }
  ExprPtr parse_additive() {
    ExprPtr l = parse_multiplicative();
    for (;;) {
      ws();
      if (i < s.size() && s[i] == '+') {
        ++i;
        ExprPtr e = expr_make(Expr::ADD);
        e->kids = {l, parse_multiplicative()};
        l = e;
      } else if (i < s.size() && s[i] == '-') {
        // '-' is an operator only when separated / not part of a name;
        // names are consumed whole by parse_qname, so a bare '-' here
        // (after ws or directly after a primary) is subtraction.
        ++i;
        ExprPtr e = expr_make(Expr::SUB);
        e->kids = {l, parse_multiplicative()};
        l = e;
      } else break;
    }
    return l;
  }
  ExprPtr parse_multiplicative() {
    ExprPtr l = parse_unary();
    for (;;) {
      Expr::Kind k;
      ws();
      if (i < s.size() && s[i] == '*') { ++i; k = Expr::MUL; }
      else if (eat_word("div")) k = Expr::DIV;
      else if (eat_word("mod")) k = Expr::MOD;
      else break;
      ExprPtr e = expr_make(k);
      e->kids = {l, parse_unary()};
      l = e;
    }
    return l;
  }
  ExprPtr parse_unary() {
    ws();
    if (i < s.size() && s[i] == '-') {
      ++i;
      ExprPtr e = expr_make(Expr::NEG);
      e->kids = {parse_unary()};
      return e;
    }
    return parse_union();
  }
  ExprPtr parse_union() {
    ExprPtr l = parse_path_expr();
    while (eat("|")) {
      ExprPtr e = expr_make(Expr::UNION);
      e->kids = {l, parse_path_expr()};
      l = e;
    }
    return l;
  }
  // Node test after axis / @ : fills step test fields.
  void parse_node_test(XStep* st) {
    ws();
    if (i < s.size() && s[i] == '*') {
      ++i;
      st->test_kind = 1;
      st->test = "*";
      return;
    }
    std::string name;
    if (!parse_qname(&name)) fail("expected node test");
    if (eat("::*")) {  // prefix:*
      st->test_kind = 2;
      st->test = name;
      return;
    }
    if (peek("(")) {
      if (name == "node" || name == "text" || name == "comment") {
        eat("(");
        if (!eat(")")) fail(name + "() takes no argument in a node test");
        st->test_kind = name == "node" ? 3 : name == "text" ? 4 : 5;
        return;
      }
      if (name == "processing-instruction") {
        eat("(");
        ws();
        if (i < s.size() && (s[i] == '\'' || s[i] == '"')) {
          st->test = parse_literal();
          st->test_kind = 7;
        } else {
          st->test_kind = 6;
        }
        if (!eat(")")) fail("expected ')' after processing-instruction(");
        return;
      }
      fail("'" + name + "()' is not a node test");
    }
    st->test_kind = 0;
    st->test = name;
  }
  std::string parse_literal() {
    ws();
    if (i >= s.size() || (s[i] != '\'' && s[i] != '"'))
      fail("expected string literal");
    char q = s[i++];
    size_t start = i;
    while (i < s.size() && s[i] != q) ++i;
    if (i >= s.size()) fail("unterminated string literal");
    std::string v = s.substr(start, i - start);
    ++i;
    return v;
  }
  void parse_predicates(std::vector<ExprPtr>* preds) {
    while (eat("[")) {
      preds->push_back(parse_or());
      if (!eat("]")) fail("expected ']'");
    }
  }
  XStep parse_step() {
    XStep st;
    ws();
    if (eat("..")) {
      st.axis = "parent";
      st.test_kind = 3;
    } else if (i < s.size() && s[i] == '.' &&
               (i + 1 >= s.size() || s[i + 1] == '/' || s[i + 1] == '[' ||
                s[i + 1] == ' ' || s[i + 1] == '\t' || s[i + 1] == ']' ||
                s[i + 1] == ')' || s[i + 1] == '|')) {
      ++i;
      st.axis = "self";
      st.test_kind = 3;
    } else if (eat("@")) {
      st.axis = "attribute";
      parse_node_test(&st);
    } else {
      // axis::test or bare test: look ahead for '::'
      size_t save = i;
      std::string name;
      if (parse_qname(&name) && peek("::")) {
        eat("::");
        static const char* k_axes[] = {
            "child", "descendant", "descendant-or-self", "self", "parent",
            "ancestor", "ancestor-or-self", "attribute", "namespace",
            "following-sibling", "preceding-sibling", "following",
            "preceding"};
        bool ok = false;
        for (const char* a : k_axes)
          if (name == a) ok = true;
        if (!ok) fail("unknown axis '" + name + "::'");
        st.axis = name;
        parse_node_test(&st);
      } else {
        i = save;
        st.axis = "child";
        parse_node_test(&st);
      }
    }
    parse_predicates(&st.preds);
    return st;
  }
  // Steps after a leading separator already consumed; first_descendant
  // means the separator was '//'.
  void parse_steps(std::vector<XStep>* steps, bool first_descendant) {
    bool desc = first_descendant;
    for (;;) {
      XStep st = parse_step();
      if (desc) {
        // //step == descendant-or-self::node()/child::step, except for
        // attribute/self/parent steps where // only widens the context.
        if (st.axis == "child") {
          XStep dos;
          dos.axis = "descendant-or-self";
          dos.test_kind = 3;
          steps->push_back(dos);
        } else if (st.axis == "attribute") {
          XStep dos;
          dos.axis = "descendant-or-self";
          dos.test_kind = 3;
          steps->push_back(dos);
        }
      }
      steps->push_back(st);
      ws();
      if (eat("//")) { desc = true; continue; }
      if (eat("/")) { desc = false; continue; }
      break;
    }
  }
  bool starts_primary() {
    ws();
    if (i >= s.size()) return false;
    char c = s[i];
    if (c == '\'' || c == '"' || c == '$' || c == '(') return true;
    if (c >= '0' && c <= '9') return true;
    if (c == '.' && i + 1 < s.size() && s[i + 1] >= '0' && s[i + 1] <= '9')
      return true;
    // function call: QName '(' but not a node-type test
    size_t save = i;
    std::string name;
    bool is_fn = false;
    if (parse_qname(&name) && peek("(") && name != "node" &&
        name != "text" && name != "comment" &&
        name != "processing-instruction")
      is_fn = true;
    i = save;
    return is_fn;
  }
  ExprPtr parse_primary() {
    ws();
    if (i >= s.size()) fail("unexpected end of expression");
    char c = s[i];
    if (c == '\'' || c == '"') {
      ExprPtr e = expr_make(Expr::LIT_STR);
      e->text = parse_literal();
      return e;
    }
    if ((c >= '0' && c <= '9') ||
        (c == '.' && i + 1 < s.size() && s[i + 1] >= '0' &&
         s[i + 1] <= '9')) {
      size_t start = i;
      while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
      if (i < s.size() && s[i] == '.') {
        ++i;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
      }
      ExprPtr e = expr_make(Expr::LIT_NUM);
      e->num = strtod(s.substr(start, i - start).c_str(), nullptr);
      return e;
    }
    if (c == '$') {
      ++i;
      ExprPtr e = expr_make(Expr::VAR);
      if (!parse_qname(&e->text)) fail("expected variable name after $");
      return e;
    }
    if (c == '(') {
      ++i;
      ExprPtr e = parse_or();
      if (!eat(")")) fail("expected ')'");
      return e;
    }
    std::string name;
    if (!parse_qname(&name)) fail("expected primary expression");
    if (!eat("(")) fail("expected '(' after function name '" + name + "'");
    ExprPtr e = expr_make(Expr::FUNC);
    e->text = name;
    if (!eat(")")) {
      for (;;) {
        e->kids.push_back(parse_or());
        if (eat(",")) continue;
        if (eat(")")) break;
        fail("expected ',' or ')' in function call");
      }
    }
    return e;
  }
  ExprPtr parse_path_expr() {
    ws();
    if (eat("//")) {
      ExprPtr e = expr_make(Expr::PATH);
      e->absolute = true;
      parse_steps(&e->steps, true);
      return e;
    }
    if (eat("/")) {
      ExprPtr e = expr_make(Expr::PATH);
      e->absolute = true;
      ws();
      // "/" alone, or "/ " followed by operator/end: root node-set.
      if (i >= s.size() || s[i] == ']' || s[i] == ')' || s[i] == '|' ||
          s[i] == ',' || peek_word("and") || peek_word("or") ||
          peek_word("div") || peek_word("mod") || s[i] == '=' ||
          s[i] == '!' || s[i] == '<' || s[i] == '>' || s[i] == '+' ||
          s[i] == '-' || s[i] == '*') {
        XStep st;
        st.axis = "self";
        st.test_kind = 3;
        e->steps.push_back(st);
        return e;
      }
      parse_steps(&e->steps, false);
      return e;
    }
    if (starts_primary()) {
      ExprPtr prim = parse_primary();
      std::vector<ExprPtr> preds;
      parse_predicates(&preds);
      ws();
      if (peek("//") || peek("/")) {
        bool desc = eat("//");
        if (!desc) eat("/");
        ExprPtr e = expr_make(Expr::FILTER);
        e->kids = {prim};
        e->preds = preds;
        parse_steps(&e->steps, desc);
        return e;
      }
      if (!preds.empty()) {
        ExprPtr e = expr_make(Expr::FILTER);
        e->kids = {prim};
        e->preds = preds;
        return e;
      }
      return prim;
    }
    ExprPtr e = expr_make(Expr::PATH);
    e->absolute = false;
    parse_steps(&e->steps, false);
    return e;
  }
};
ExprPtr xslt_parse_expr(const std::string& s) {
  if (trim(s).empty()) xslt_fail("empty XPath expression");
  XParser p(s);
  return p.parse();
}

// ---- stylesheet model ----
struct XPattern {
  bool root_only = false;
  std::vector<XStep> steps;
  std::vector<int> seps;  // per step: 0 start, 1 child, 2 descendant,
                          // 3 absolute (parent must be document)
  double priority = 0;
};
struct XTemplate {
  std::shared_ptr<XmlNode> node;
  std::vector<XPattern> patterns;
  std::string name;
  std::string mode;
  bool has_priority = false;
  double priority = 0;
  int precedence = 0;
  long order = 0;
};
struct XGlobal {
  std::string name;
  std::shared_ptr<XmlNode> node;
  bool is_param = false;
  int precedence = 0;
  long order = 0;
};
struct XKey {
  std::string name;
  std::vector<XPattern> patterns;
  ExprPtr use;
};
struct XOutput {
  std::string method;  // "", xml, html, text
  bool indent = false;
  bool has_indent = false;
  std::string encoding;
  std::string version;
  std::string standalone;
  bool omit_decl = false;
  bool has_omit = false;
  std::string doctype_public;
  std::string doctype_system;
  std::vector<std::string> cdata_elements;
};
struct XStylesheet {
  std::vector<XTemplate> templates;
  std::vector<XGlobal> globals;
  std::vector<XKey> keys;
  XOutput output;
  std::vector<std::string> strip_space;
  std::vector<std::string> preserve_space;
  std::map<std::string, std::vector<std::shared_ptr<XmlNode>>> attr_sets;
  std::set<std::string> xsl_prefixes;
  std::map<std::string, std::string> ns;  // prefix -> URI (root decls)
  std::set<std::string> extension_prefixes;
  std::set<std::string> decimal_formats;
  std::string base_url;
  std::shared_ptr<XmlNode> root;
  bool simplified = false;
  bool is_xsl(const XmlNode& n, const char* local) const {
    if (n.type != NODE_ELEMENT) return false;
    std::string p = xslt_prefix(n.name);
    if (p.empty() || xslt_local(n.name) != local) return false;
    return xsl_prefixes.count(p) || p == "xsl";
  }
  bool is_xsl_any(const XmlNode& n) const {
    if (n.type != NODE_ELEMENT) return false;
    std::string p = xslt_prefix(n.name);
    return !p.empty() && (xsl_prefixes.count(p) || p == "xsl");
  }
  const std::string* attr(const XmlNode& n, const char* name) const {
    return find_attr(n, name);
  }
  std::string req_attr(const XmlNode& n, const char* name) const {
    const std::string* v = find_attr(n, name);
    if (!v)
      xslt_fail(std::string("xsl:") + xslt_local(n.name) +
                " requires attribute '" + name + "'");
    return *v;
  }
};

const char* const k_xslt_ns = "http://www.w3.org/1999/XSL/Transform";
const char* const k_msxsl_ns = "urn:schemas-microsoft-com:xslt";
const char* const k_exsl_common_ns = "http://exslt.org/common";

bool xslt_known_function(const std::string& name,
                         const XStylesheet* sheet) {
  static const char* const k_fns[] = {
      "last", "position", "count", "id", "local-name", "namespace-uri",
      "name", "string", "concat", "starts-with", "contains",
      "substring-before", "substring-after", "substring", "string-length",
      "normalize-space", "translate", "boolean", "not", "true", "false",
      "lang", "number", "sum", "floor", "ceiling", "round", "current",
      "document", "key", "format-number", "generate-id", "system-property",
      "element-available", "function-available", "unparsed-entity-uri"};
  std::string p = xslt_prefix(name);
  std::string local = xslt_local(name);
  if (!p.empty()) {
    // msxsl:node-set() / exsl:node-set() are the one extension function
    // pair implemented; everything else extension is named-fail.
    if (local == "node-set" && sheet) {
      auto it = sheet->ns.find(p);
      if (it != sheet->ns.end() &&
          (it->second == k_msxsl_ns || it->second == k_exsl_common_ns))
        return true;
      if (p == "msxsl" || p == "exsl") return true;
    }
    return false;
  }
  for (const char* f : k_fns)
    if (local == f) return true;
  return false;
}
void xslt_validate_expr(const ExprPtr& e, const XStylesheet* sheet,
                        const std::string& where) {
  if (!e) return;
  if (e->kind == Expr::FUNC && !xslt_known_function(e->text, sheet))
    xslt_fail("unsupported XPath function '" + e->text + "()' in " + where +
              " (extension/script functions are not implemented)");
  for (auto& st : e->steps) {
    if (st.axis == "namespace")
      xslt_fail("XPath namespace axis is not supported in " + where +
                " (namespaces are not resolved)");
    for (auto& p : st.preds) xslt_validate_expr(p, sheet, where);
  }
  for (auto& p : e->preds) xslt_validate_expr(p, sheet, where);
  for (auto& k : e->kids) xslt_validate_expr(k, sheet, where);
}
ExprPtr xslt_checked_expr(const std::string& s, const XStylesheet* sheet,
                          const std::string& where) {
  ExprPtr e = xslt_parse_expr(s);
  xslt_validate_expr(e, sheet, where);
  return e;
}
// Validate an attribute value template: parse each {expr}.
void xslt_validate_avt(const std::string& s, const XStylesheet* sheet,
                       const std::string& where) {
  size_t i = 0;
  while (i < s.size()) {
    if (s[i] == '{') {
      if (i + 1 < s.size() && s[i + 1] == '{') { i += 2; continue; }
      size_t close = std::string::npos;
      char q = 0;
      int depth = 0;
      for (size_t j = i + 1; j < s.size(); ++j) {
        char c = s[j];
        if (q) { if (c == q) q = 0; }
        else if (c == '\'' || c == '"') q = c;
        else if (c == '{') ++depth;
        else if (c == '}') {
          if (depth == 0) { close = j; break; }
          --depth;
        }
      }
      if (close == std::string::npos)
        xslt_fail("unterminated attribute value template in " + where +
                  ": '" + s + "'");
      xslt_checked_expr(s.substr(i + 1, close - i - 1), sheet, where);
      i = close + 1;
    } else if (s[i] == '}') {
      if (i + 1 < s.size() && s[i + 1] == '}') { i += 2; continue; }
      xslt_fail("unmatched '}' in attribute value template in " + where +
                ": '" + s + "'");
    } else {
      ++i;
    }
  }
}

// Parse a match pattern (union of location-path patterns).
std::vector<XPattern> xslt_parse_patterns(const std::string& s_in,
                                          const XStylesheet* sheet) {
  std::string s = trim(s_in);
  if (s.empty()) xslt_fail("empty match pattern");
  // split on top-level '|'
  std::vector<std::string> parts;
  size_t start = 0;
  char q = 0;
  int bracket = 0;
  for (size_t i = 0; i < s.size(); ++i) {
    char c = s[i];
    if (q) { if (c == q) q = 0; }
    else if (c == '\'' || c == '"') q = c;
    else if (c == '[') ++bracket;
    else if (c == ']') { if (bracket) --bracket; }
    else if (c == '|' && !bracket) {
      parts.push_back(s.substr(start, i - start));
      start = i + 1;
    }
  }
  parts.push_back(s.substr(start));
  std::vector<XPattern> out;
  for (std::string part : parts) {
    part = trim(part);
    if (part.empty()) xslt_fail("empty alternative in match pattern '" + s + "'");
    XPattern pat;
    if (part == "/") {
      pat.root_only = true;
      pat.priority = 0.5;
      out.push_back(pat);
      continue;
    }
    if (part.rfind("id(", 0) == 0 || part.rfind("key(", 0) == 0)
      xslt_fail("match pattern '" + part +
                "' is not supported (id()/key() patterns parked)");
    XParser p(part);
    int sep = 0;
    if (p.eat("//")) sep = 2;
    else if (p.eat("/")) sep = 3;
    for (;;) {
      XStep st = p.parse_step();
      if (st.axis != "child" && st.axis != "attribute")
        xslt_fail("match pattern step axis '" + st.axis +
                  "::' is not supported in '" + part + "'");
      for (auto& pr : st.preds)
        xslt_validate_expr(pr, sheet, "match pattern '" + part + "'");
      pat.steps.push_back(st);
      pat.seps.push_back(sep);
      if (p.eat("//")) { sep = 2; continue; }
      if (p.eat("/")) { sep = 1; continue; }
      break;
    }
    if (!p.eof())
      xslt_fail("trailing characters in match pattern '" + part + "'");
    // default priority (XSLT 1.0 5.5)
    if (pat.steps.size() == 1 && pat.seps[0] == 0 &&
        pat.steps[0].preds.empty()) {
      const XStep& st = pat.steps[0];
      if (st.test_kind == 0 || st.test_kind == 7) pat.priority = 0;
      else if (st.test_kind == 2) pat.priority = -0.25;
      else pat.priority = -0.5;
    } else {
      pat.priority = 0.5;
    }
    out.push_back(pat);
  }
  return out;
}

bool xslt_is_instruction(const std::string& local) {
  static const char* const k_inst[] = {
      "apply-templates", "apply-imports", "call-template", "for-each",
      "value-of", "copy-of", "copy", "number", "choose", "if", "text",
      "comment", "processing-instruction", "element", "attribute",
      "variable", "param", "with-param", "sort", "when", "otherwise",
      "message", "fallback"};
  for (const char* n : k_inst)
    if (local == n) return true;
  return false;
}

// Static validation of template content (compile-time named failures).
void xslt_validate_children(const XStylesheet& sheet, const XmlNode& parent,
                            const std::string& where) {
  std::string parent_local =
      sheet.is_xsl_any(parent) ? xslt_local(parent.name) : std::string();
  for (auto& c : parent.children) {
    if (c->type != NODE_ELEMENT) continue;
    if (sheet.is_xsl_any(*c)) {
      std::string local = xslt_local(c->name);
      if (local == "sort" && parent_local != "apply-templates" &&
          parent_local != "for-each")
        xslt_fail("xsl:sort is only allowed in xsl:apply-templates / "
                  "xsl:for-each");
      if (local == "with-param" && parent_local != "apply-templates" &&
          parent_local != "call-template")
        xslt_fail("xsl:with-param is only allowed in "
                  "xsl:apply-templates / xsl:call-template");
      if (local == "param" && parent_local != "template")
        xslt_fail("xsl:param is only allowed in xsl:template here");
      if ((local == "when" || local == "otherwise") &&
          parent_local != "choose")
        xslt_fail("xsl:" + local + " is only allowed in xsl:choose");
      if (!xslt_is_instruction(local))
        xslt_fail("unsupported XSLT instruction xsl:" + local + " in " +
                  where);
      auto check_expr_attr = [&](const char* a, bool required) {
        const std::string* v = find_attr(*c, a);
        if (!v) {
          if (required)
            xslt_fail("xsl:" + local + " requires attribute '" + a + "'");
          return;
        }
        xslt_checked_expr(*v, &sheet, "xsl:" + local + " @" + a);
      };
      auto check_avt_attr = [&](const char* a) {
        const std::string* v = find_attr(*c, a);
        if (v) xslt_validate_avt(*v, &sheet, "xsl:" + local + " @" + a);
      };
      if (local == "apply-templates" || local == "for-each")
        check_expr_attr("select", local == "for-each");
      else if (local == "value-of" || local == "copy-of")
        check_expr_attr("select", true);
      else if (local == "if" || local == "when")
        check_expr_attr("test", true);
      else if (local == "variable" || local == "param" ||
               local == "with-param") {
        sheet.req_attr(*c, "name");
        check_expr_attr("select", false);
      } else if (local == "call-template") {
        sheet.req_attr(*c, "name");
      } else if (local == "sort") {
        check_expr_attr("select", false);
        const std::string* lang = find_attr(*c, "lang");
        if (lang && !lang->empty() && *lang != "en" &&
            lang->rfind("en-", 0) != 0)
          xslt_fail("xsl:sort lang='" + *lang +
                    "' collation is not supported (codepoint order only)");
        const std::string* dt = find_attr(*c, "data-type");
        if (dt && *dt != "text" && *dt != "number")
          xslt_fail("xsl:sort data-type='" + *dt + "' is not supported");
        const std::string* ord = find_attr(*c, "order");
        if (ord && *ord != "ascending" && *ord != "descending")
          xslt_fail("xsl:sort order='" + *ord + "' is invalid");
      } else if (local == "number") {
        check_expr_attr("value", false);
        const std::string* lvl = find_attr(*c, "level");
        if (lvl && *lvl != "single" && *lvl != "any" && *lvl != "multiple")
          xslt_fail("xsl:number level='" + *lvl + "' is invalid");
        if (find_attr(*c, "count"))
          xslt_parse_patterns(*find_attr(*c, "count"), &sheet);
        if (find_attr(*c, "from"))
          xslt_parse_patterns(*find_attr(*c, "from"), &sheet);
      } else if (local == "element" || local == "attribute" ||
                 local == "processing-instruction") {
        sheet.req_attr(*c, "name");
        check_avt_attr("name");
        const std::string* ns = find_attr(*c, "namespace");
        if (ns && !ns->empty())
          xslt_fail("xsl:" + local +
                    " namespace attribute is not supported (namespaces "
                    "are not resolved)");
      } else if (local == "message") {
        const std::string* t = find_attr(*c, "terminate");
        if (t && *t != "yes" && *t != "no")
          xslt_fail("xsl:message terminate='" + *t + "' is invalid");
      }
      xslt_validate_children(sheet, *c, where);
    } else {
      // literal result element or extension element
      std::string p = xslt_prefix(c->name);
      bool is_ext = !p.empty() && sheet.extension_prefixes.count(p);
      auto nsit = sheet.ns.find(p);
      if (!p.empty() && nsit != sheet.ns.end() &&
          nsit->second == k_msxsl_ns)
        is_ext = true;
      if (is_ext) {
        bool has_fallback = false;
        for (auto& g : c->children)
          if (sheet.is_xsl(*g, "fallback")) has_fallback = true;
        if (!has_fallback)
          xslt_fail("unsupported extension element <" + c->name +
                    "> (script/extension elements are not implemented; "
                    "no xsl:fallback present)");
      }
      for (auto& a : c->attrs) {
        if (a.first.rfind("xmlns", 0) == 0) continue;
        if (!xslt_prefix(a.first).empty() &&
            (sheet.xsl_prefixes.count(xslt_prefix(a.first)) ||
             xslt_prefix(a.first) == "xsl"))
          continue;
        xslt_validate_avt(a.second, &sheet,
                          "literal element <" + c->name + "> @" + a.first);
      }
      xslt_validate_children(sheet, *c, where);
    }
  }
}

// Resolve a stylesheet/document href against a base URL/path.
// VFS-local only: any scheme other than file: is a named failure.
std::string xslt_resolve_href(const std::string& href,
                              const std::string& base) {
  std::string h = trim(href);
  if (h.empty()) xslt_fail("empty href in document()/include/import");
  size_t hash = h.find('#');
  if (hash != std::string::npos)
    xslt_fail("fragment identifier in '" + h +
              "' is not supported (no DTD ID typing)");
  size_t scheme = h.find("://");
  if (scheme != std::string::npos) {
    std::string sch = h.substr(0, scheme);
    if (sch == "file") {
      h = h.substr(scheme + 3);
      // file:///C:/path -> C:/path ; file://host/path -> named fail
      if (h.size() >= 3 && h[0] == '/' && h[2] == ':') h = h.substr(1);
      else if (!h.empty() && h[0] != '/')
        xslt_fail("file:// host in '" + href + "' is not supported");
    } else {
      xslt_fail("external resource '" + href +
                "' refused: document()/include/import are VFS-local only, "
                "no network fetch");
    }
  }
  // Windows drive / absolute paths pass through.
  bool absolute = (!h.empty() && (h[0] == '/' || h[0] == '\\')) ||
                  (h.size() >= 2 && h[1] == ':');
  if (absolute || base.empty()) return h;
  std::string b = base;
  size_t slash = b.find_last_of("/\\");
  if (slash == std::string::npos) return h;
  return b.substr(0, slash + 1) + h;
}

// Load + parse an XML file from the guest VFS (document/include/import).
std::shared_ptr<XmlNode> xslt_load_vfs_document(const std::string& path,
                                                const char* what) {
  std::string bytes, err;
  if (!read_guest_file(path, &bytes, &err))
    xslt_fail(std::string(what) + ": " + err);
  std::string utf8, enc_err;
  if (!decode_input(bytes, &utf8, &enc_err))
    xslt_fail(std::string(what) + " '" + path + "': " + enc_err);
  auto doc = std::make_shared<DocState>();
  doc->document = make_node(NODE_DOCUMENT, "", "", doc);
  doc->url = path;
  Parser p;
  p.s = utf8;
  p.preserve_ws = true;  // XSLT source whitespace is preserved by default
  if (!p.parse_document(doc->document, doc))
    xslt_fail(std::string(what) + " '" + path + "' parse error line " +
              std::to_string(p.err.line) + ": " + p.err.reason);
  doc->decl = p.decl;
  return doc->document;
}

struct XCompileState {
  long order = 0;
  std::vector<std::string> include_stack;
};
void xslt_compile_into(XStylesheet& sheet,
                       const std::shared_ptr<XmlNode>& root_el,
                       const std::string& base_url, int precedence,
                       XCompileState& state);

void xslt_collect_ns(XStylesheet& sheet, const XmlNode& root_el) {
  for (auto& a : root_el.attrs) {
    if (a.first == "xmlns") sheet.ns[""] = a.second;
    else if (a.first.rfind("xmlns:", 0) == 0)
      sheet.ns[a.first.substr(6)] = a.second;
  }
  for (auto& kv : sheet.ns)
    if (kv.second == k_xslt_ns && !kv.first.empty())
      sheet.xsl_prefixes.insert(kv.first);
  const std::string* ext = find_attr(root_el, "extension-element-prefixes");
  if (!ext) {
    // also xsl:extension-element-prefixes on simplified stylesheet
    for (auto& a : root_el.attrs)
      if (xslt_local(a.first) == "extension-element-prefixes") ext = &a.second;
  }
  if (ext) {
    std::string cur;
    for (char c : *ext + " ") {
      if (c == ' ' || c == '\t') {
        if (!cur.empty()) sheet.extension_prefixes.insert(cur);
        cur.clear();
      } else cur += c;
    }
  }
}

void xslt_compile_into(XStylesheet& sheet,
                       const std::shared_ptr<XmlNode>& root_el,
                       const std::string& base_url, int precedence,
                       XCompileState& state) {
  xslt_collect_ns(sheet, *root_el);
  std::string local = xslt_local(root_el->name);
  bool is_sheet = (local == "stylesheet" || local == "transform") &&
                  sheet.is_xsl_any(*root_el);
  if (!is_sheet) {
    // Simplified stylesheet: literal result element with xsl:version.
    const std::string* ver = nullptr;
    for (auto& a : root_el->attrs)
      if (xslt_local(a.first) == "version" &&
          (sheet.xsl_prefixes.count(xslt_prefix(a.first)) ||
           xslt_prefix(a.first) == "xsl"))
        ver = &a.second;
    if (!ver)
      xslt_fail("stylesheet root <" + root_el->name +
                "> is not xsl:stylesheet/xsl:transform and has no "
                "xsl:version (not a stylesheet)");
    if (*ver != "1.0")
      xslt_fail("xsl:version='" + *ver +
                "' simplified stylesheet is not supported (XSLT 1.0 only)");
    sheet.simplified = true;
    sheet.root = root_el;
    xslt_validate_children(sheet, *root_el, "simplified stylesheet");
    // Wrap: template match="/" whose body is the literal element itself.
    // Represented by a synthetic template node holding root as only child.
    auto wrap = make_node(NODE_ELEMENT, "xsl:template", "", root_el->doc);
    wrap->children.push_back(root_el);
    XTemplate t;
    t.node = wrap;
    t.patterns = xslt_parse_patterns("/", &sheet);
    t.precedence = precedence;
    t.order = state.order++;
    sheet.templates.push_back(t);
    return;
  }
  const std::string* ver = find_attr(*root_el, "version");
  if (!ver) xslt_fail("xsl:stylesheet requires version attribute");
  if (*ver != "1.0")
    xslt_fail("xsl:stylesheet version='" + *ver +
              "' is not supported (XSLT 1.0 only)");
  if (!sheet.root) {
    sheet.root = root_el;
    sheet.base_url = base_url;
  }
  bool seen_non_import = false;
  for (auto& c : root_el->children) {
    if (c->type == NODE_TEXT) {
      if (!xslt_is_ws_text(c->value))
        xslt_fail("character data at stylesheet top level");
      continue;
    }
    if (c->type != NODE_ELEMENT) continue;  // comments/PIs ignored
    if (!sheet.is_xsl_any(*c)) {
      std::string pfx = xslt_prefix(c->name);
      auto nsit = sheet.ns.find(pfx);
      if ((!pfx.empty() && sheet.extension_prefixes.count(pfx)) ||
          (nsit != sheet.ns.end() && nsit->second == k_msxsl_ns))
        xslt_fail("unsupported top-level extension element <" + c->name +
                  "> (script/extension elements are not implemented)");
      if (pfx.empty())
        xslt_fail("top-level element <" + c->name +
                  "> is not in a namespace (not a stylesheet element)");
      continue;  // user data element: ignored per spec
    }
    std::string el = xslt_local(c->name);
    if (el == "import" || el == "include") {
      if (el == "import" && seen_non_import)
        xslt_fail("xsl:import must precede other top-level elements");
      std::string href = sheet.req_attr(*c, "href");
      std::string path = xslt_resolve_href(href, base_url);
      for (auto& p : state.include_stack)
        if (p == path)
          xslt_fail("circular xsl:" + el + " of '" + path + "'");
      auto doc_node = xslt_load_vfs_document(path, "xsl:include/import");
      std::shared_ptr<XmlNode> sub_root;
      for (auto& ch : doc_node->children)
        if (ch->type == NODE_ELEMENT) sub_root = ch;
      if (!sub_root)
        xslt_fail("xsl:" + el + " '" + path + "' has no root element");
      state.include_stack.push_back(path);
      xslt_compile_into(sheet, sub_root, path,
                        el == "import" ? precedence - 1 : precedence, state);
      state.include_stack.pop_back();
      continue;
    }
    seen_non_import = true;
    if (el == "template") {
      XTemplate t;
      t.node = c;
      t.precedence = precedence;
      t.order = state.order++;
      const std::string* match = find_attr(*c, "match");
      const std::string* name = find_attr(*c, "name");
      if (!match && !name)
        xslt_fail("xsl:template requires match or name attribute");
      if (match) t.patterns = xslt_parse_patterns(*match, &sheet);
      if (name) t.name = *name;
      if (const std::string* m = find_attr(*c, "mode")) t.mode = *m;
      if (const std::string* pr = find_attr(*c, "priority")) {
        char* endp = nullptr;
        t.priority = strtod(pr->c_str(), &endp);
        if (!endp || *endp)
          xslt_fail("xsl:template priority='" + *pr + "' is not a number");
        t.has_priority = true;
      }
      xslt_validate_children(sheet, *c, "xsl:template");
      sheet.templates.push_back(t);
    } else if (el == "output") {
      XOutput& o = sheet.output;
      if (const std::string* m = find_attr(*c, "method")) {
        if (*m != "xml" && *m != "html" && *m != "text")
          xslt_fail("xsl:output method='" + *m +
                    "' is not supported (xml/html/text only)");
        o.method = *m;
      }
      if (const std::string* v = find_attr(*c, "indent")) {
        if (*v != "yes" && *v != "no")
          xslt_fail("xsl:output indent='" + *v + "' is invalid");
        o.indent = *v == "yes";
        o.has_indent = true;
      }
      if (const std::string* v = find_attr(*c, "encoding")) {
        std::string enc = *v;
        for (char& ch : enc)
          if (ch >= 'A' && ch <= 'Z') ch += 32;
        if (enc != "utf-8" && enc != "utf-16" && enc != "iso-8859-1" &&
            enc != "windows-1252" && enc != "us-ascii")
          xslt_fail("xsl:output encoding='" + *v +
                    "' is not supported (utf-8/utf-16/iso-8859-1/"
                    "windows-1252/us-ascii)");
        o.encoding = enc;
      }
      if (const std::string* v = find_attr(*c, "version")) o.version = *v;
      if (const std::string* v = find_attr(*c, "standalone")) {
        if (*v != "yes" && *v != "no")
          xslt_fail("xsl:output standalone='" + *v + "' is invalid");
        o.standalone = *v;
      }
      if (const std::string* v = find_attr(*c, "omit-xml-declaration")) {
        if (*v != "yes" && *v != "no")
          xslt_fail("xsl:output omit-xml-declaration='" + *v +
                    "' is invalid");
        o.omit_decl = *v == "yes";
        o.has_omit = true;
      }
      if (const std::string* v = find_attr(*c, "doctype-public"))
        o.doctype_public = *v;
      if (const std::string* v = find_attr(*c, "doctype-system"))
        o.doctype_system = *v;
      if (const std::string* v = find_attr(*c, "cdata-section-elements")) {
        std::string cur;
        for (char ch : *v + " ") {
          if (ch == ' ' || ch == '\t') {
            if (!cur.empty()) o.cdata_elements.push_back(cur);
            cur.clear();
          } else cur += ch;
        }
      }
    } else if (el == "key") {
      XKey k;
      k.name = sheet.req_attr(*c, "name");
      k.patterns =
          xslt_parse_patterns(sheet.req_attr(*c, "match"), &sheet);
      k.use = xslt_checked_expr(sheet.req_attr(*c, "use"), &sheet,
                                "xsl:key @use");
      sheet.keys.push_back(k);
    } else if (el == "variable" || el == "param") {
      XGlobal g;
      g.name = sheet.req_attr(*c, "name");
      g.node = c;
      g.is_param = el == "param";
      g.precedence = precedence;
      g.order = state.order++;
      if (const std::string* sel = find_attr(*c, "select"))
        xslt_checked_expr(*sel, &sheet, "xsl:" + el + " @select");
      xslt_validate_children(sheet, *c, "xsl:" + el);
      sheet.globals.push_back(g);
    } else if (el == "strip-space" || el == "preserve-space") {
      std::string elems = sheet.req_attr(*c, "elements");
      std::string cur;
      std::vector<std::string>& dst =
          el == "strip-space" ? sheet.strip_space : sheet.preserve_space;
      for (char ch : elems + " ") {
        if (ch == ' ' || ch == '\t') {
          if (!cur.empty()) dst.push_back(cur);
          cur.clear();
        } else cur += ch;
      }
    } else if (el == "attribute-set") {
      std::string name = sheet.req_attr(*c, "name");
      for (auto& g : c->children) {
        if (g->type == NODE_ELEMENT && !sheet.is_xsl(*g, "attribute"))
          xslt_fail("xsl:attribute-set may only contain xsl:attribute");
      }
      xslt_validate_children(sheet, *c, "xsl:attribute-set");
      sheet.attr_sets[name].push_back(c);
    } else if (el == "decimal-format") {
      const std::string* n = find_attr(*c, "name");
      sheet.decimal_formats.insert(n ? *n : std::string());
    } else if (el == "namespace-alias") {
      xslt_fail("xsl:namespace-alias is not supported (namespaces are "
                "not resolved)");
    } else {
      xslt_fail("unsupported top-level XSLT element xsl:" + el);
    }
  }
}

std::shared_ptr<XStylesheet> xslt_compile(const NodeRef& sheet_ref,
                                          std::string* err) {
  try {
    if (sheet_ref.is_attr || !sheet_ref.node)
      xslt_fail("stylesheet is not a document/element node");
    std::shared_ptr<XmlNode> root_el;
    std::string base_url;
    if (sheet_ref.node->type == NODE_DOCUMENT) {
      for (auto& c : sheet_ref.node->children)
        if (c->type == NODE_ELEMENT) root_el = c;
      if (sheet_ref.node->doc) base_url = sheet_ref.node->doc->url;
      if (!root_el) xslt_fail("stylesheet document has no root element");
    } else if (sheet_ref.node->type == NODE_ELEMENT) {
      root_el = sheet_ref.node;
      if (root_el->doc) base_url = root_el->doc->url;
    } else {
      xslt_fail("stylesheet node type is not document/element");
    }
    auto sheet = std::make_shared<XStylesheet>();
    XCompileState state;
    xslt_compile_into(*sheet, root_el, base_url, 0, state);
    if (sheet->templates.empty())
      xslt_fail("stylesheet contains no templates");
    return sheet;
  } catch (const XsltError& e) {
    *err = e.msg;
    return nullptr;
  }
}

// ---- transform execution ----
struct XsltCtx {
  NodeRef node;
  long pos = 1;
  long size = 1;
  NodeRef current;
  std::string mode;
  int template_precedence = 0;
};
struct XEnv {
  std::map<std::string, XsltValue> vars;
  std::shared_ptr<XEnv> parent;
};
using XEnvPtr = std::shared_ptr<XEnv>;
XEnvPtr xenv_child(const XEnvPtr& parent) {
  auto e = std::make_shared<XEnv>();
  e->parent = parent;
  return e;
}

struct XEngine {
  std::shared_ptr<XStylesheet> sheet;
  std::map<std::string, XsltValue> processor_params;
  int depth = 0;
  NodeRef source_root;             // document node of the source
  XEnvPtr global_env;
  std::set<std::string> evaluating_globals;
  std::set<std::string> done_globals;
  std::map<std::string, std::shared_ptr<XmlNode>> doc_cache;
  std::map<const XmlNode*, long> order_index;
  std::map<const XmlNode*, long> doc_seq;
  long next_doc_seq = 1;
  std::map<std::string, long> gen_ids;
  long next_gen = 1;
  std::map<std::string, std::map<std::string, std::vector<NodeRef>>>
      key_cache;
  std::vector<std::shared_ptr<XmlNode>> result_stack;
  long result_nodes = 0;

  // -- document order --
  std::shared_ptr<XmlNode> root_of(const NodeRef& r) {
    std::shared_ptr<XmlNode> n = r.is_attr ? r.attr_owner : r.node;
    if (!n) return nullptr;
    while (auto p = n->parent.lock()) n = p;
    return n;
  }
  void index_tree(const std::shared_ptr<XmlNode>& n, long* counter) {
    order_index[n.get()] = (*counter)++;
    for (auto& c : n->children) index_tree(c, counter);
  }
  // (doc sequence, preorder index, attribute sub-index)
  void order_key(const NodeRef& r, long* seq, long* idx, long* sub) {
    auto root = root_of(r);
    const XmlNode* root_ptr = root ? root.get() : nullptr;
    auto it = doc_seq.find(root_ptr);
    if (it == doc_seq.end()) {
      doc_seq[root_ptr] = next_doc_seq++;
      long counter = 0;
      if (root) index_tree(root, &counter);
      it = doc_seq.find(root_ptr);
    }
    *seq = it->second;
    const XmlNode* n = r.is_attr
                           ? (r.attr_owner ? r.attr_owner.get() : nullptr)
                           : (r.node ? r.node.get() : nullptr);
    auto iit = order_index.find(n);
    if (iit == order_index.end()) {
      // Detached node not under an indexed root: index its own tree.
      auto top = root_of(r);
      long counter = 0;
      if (top) index_tree(top, &counter);
      iit = order_index.find(n);
    }
    *idx = iit == order_index.end() ? 0 : iit->second;
    *sub = 0;
    if (r.is_attr && r.attr_owner) {
      *sub = 1;
      for (size_t k = 0; k < r.attr_owner->attrs.size(); ++k)
        if (r.attr_owner->attrs[k].first == r.attr_name)
          *sub = 1 + (long)k;
    }
  }
  bool node_before(const NodeRef& a, const NodeRef& b) {
    long sa, ia, ua, sb, ib, ub;
    order_key(a, &sa, &ia, &ua);
    order_key(b, &sb, &ib, &ub);
    if (sa != sb) return sa < sb;
    if (ia != ib) return ia < ib;
    return ua < ub;
  }
  static bool same_node(const NodeRef& a, const NodeRef& b) {
    return a.is_attr == b.is_attr && a.node == b.node &&
           a.attr_owner == b.attr_owner && a.attr_name == b.attr_name;
  }
  std::vector<NodeRef> sort_nodes(std::vector<NodeRef> v) {
    std::stable_sort(v.begin(), v.end(),
                     [&](const NodeRef& a, const NodeRef& b) {
                       return node_before(a, b);
                     });
    std::vector<NodeRef> out;
    for (auto& r : v) {
      if (!out.empty() && same_node(out.back(), r)) continue;
      out.push_back(r);
    }
    return out;
  }

  // -- axis / node test --
  bool test_matches(const XStep& st, const NodeRef& r) {
    if (st.axis == "attribute") {
      if (!r.is_attr) return false;
      if (st.test_kind == 1) return true;
      if (st.test_kind == 2)
        return xslt_prefix(r.attr_name) == st.test;
      return r.attr_name == st.test;
    }
    if (r.is_attr) return st.test_kind == 3;  // node() only
    if (!r.node) return false;
    switch (st.test_kind) {
      case 3: return true;
      case 4:
        return r.node->type == NODE_TEXT || r.node->type == NODE_CDATA;
      case 5: return r.node->type == NODE_COMMENT;
      case 6: return r.node->type == NODE_PI;
      case 7:
        return r.node->type == NODE_PI && r.node->name == st.test;
      case 1: return r.node->type == NODE_ELEMENT;
      case 2:
        return r.node->type == NODE_ELEMENT &&
               xslt_prefix(r.node->name) == st.test;
      default:
        return r.node->type == NODE_ELEMENT && r.node->name == st.test;
    }
  }
  void collect_descendants(const std::shared_ptr<XmlNode>& n,
                           std::vector<NodeRef>* out) {
    for (auto& c : n->children) {
      out->push_back(ref_of(c));
      collect_descendants(c, out);
    }
  }
  // Axis nodes in axis order (reverse axes nearest-first), unfiltered.
  std::vector<NodeRef> axis_nodes(const std::string& axis,
                                  const NodeRef& ctx) {
    std::vector<NodeRef> out;
    if (axis == "namespace")
      xslt_fail("XPath namespace axis is not supported (namespaces are "
                "not resolved)");
    if (axis == "self") {
      out.push_back(ctx);
      return out;
    }
    if (axis == "parent") {
      if (ctx.is_attr) {
        if (ctx.attr_owner) out.push_back(ref_of(ctx.attr_owner));
      } else if (ctx.node) {
        if (auto p = ctx.node->parent.lock()) out.push_back(ref_of(p));
      }
      return out;
    }
    if (axis == "attribute") {
      if (!ctx.is_attr && ctx.node && ctx.node->type == NODE_ELEMENT)
        for (auto& a : ctx.node->attrs)
          out.push_back(ref_attr(ctx.node, a.first));
      return out;
    }
    if (axis == "child") {
      if (!ctx.is_attr && ctx.node)
        for (auto& c : ctx.node->children) out.push_back(ref_of(c));
      return out;
    }
    if (axis == "descendant" || axis == "descendant-or-self") {
      if (axis == "descendant-or-self") out.push_back(ctx);
      if (!ctx.is_attr && ctx.node) collect_descendants(ctx.node, &out);
      return out;
    }
    if (axis == "ancestor" || axis == "ancestor-or-self") {
      if (axis == "ancestor-or-self") out.push_back(ctx);
      std::shared_ptr<XmlNode> n =
          ctx.is_attr ? ctx.attr_owner
                      : (ctx.node ? ctx.node->parent.lock() : nullptr);
      // For attribute context the owner element is an ancestor.
      for (; n; n = n->parent.lock()) out.push_back(ref_of(n));
      return out;
    }
    if (axis == "following-sibling" || axis == "preceding-sibling") {
      if (ctx.is_attr || !ctx.node) return out;
      auto p = ctx.node->parent.lock();
      if (!p) return out;
      bool seen = false;
      std::vector<NodeRef> sibs;
      for (auto& c : p->children) {
        if (c == ctx.node) { seen = true; continue; }
        if (axis == "following-sibling" && seen) sibs.push_back(ref_of(c));
        if (axis == "preceding-sibling" && !seen) sibs.push_back(ref_of(c));
      }
      if (axis == "preceding-sibling")
        std::reverse(sibs.begin(), sibs.end());
      return sibs;
    }
    if (axis == "following" || axis == "preceding") {
      auto root = root_of(ctx);
      if (!root) return out;
      std::vector<NodeRef> all;
      all.push_back(ref_of(root));
      collect_descendants(root, &all);
      std::shared_ptr<XmlNode> self_node =
          ctx.is_attr ? ctx.attr_owner : ctx.node;
      for (auto& r : all) {
        if (r.node == self_node) continue;
        bool before = node_before(r, ref_of(self_node));
        bool is_anc = is_ancestor(r.node, self_node);
        bool is_desc = self_node && is_ancestor(self_node, r.node);
        if (axis == "following" && !before && !is_desc) out.push_back(r);
        if (axis == "preceding" && before && !is_anc) out.push_back(r);
      }
      if (axis == "preceding") std::reverse(out.begin(), out.end());
      return out;
    }
    xslt_fail("unsupported XPath axis '" + axis + "::'");
  }
  std::vector<NodeRef> apply_predicates(std::vector<NodeRef> cand,
                                        const std::vector<ExprPtr>& preds,
                                        const XsltCtx& ctx, const XEnvPtr& env) {
    for (auto& pred : preds) {
      std::vector<NodeRef> kept;
      for (size_t k = 0; k < cand.size(); ++k) {
        XsltCtx c = ctx;
        c.node = cand[k];
        c.pos = (long)k + 1;
        c.size = (long)cand.size();
        XsltValue v = eval(pred, c, env);
        bool keep;
        if (v.type == XsltValue::NUMBER)
          keep = v.num == (double)(k + 1);
        else
          keep = xslt_to_bool(v);
        if (keep) kept.push_back(cand[k]);
      }
      cand = kept;
    }
    return cand;
  }
  std::vector<NodeRef> eval_steps(std::vector<NodeRef> current,
                                  const std::vector<XStep>& steps,
                                  const XsltCtx& ctx, const XEnvPtr& env) {
    for (auto& st : steps) {
      std::vector<NodeRef> all;
      for (auto& node : current) {
        std::vector<NodeRef> cand;
        for (auto& r : axis_nodes(st.axis, node))
          if (test_matches(st, r)) cand.push_back(r);
        cand = apply_predicates(cand, st.preds, ctx, env);
        for (auto& r : cand) all.push_back(r);
      }
      current = sort_nodes(all);
    }
    return current;
  }

  // -- variables / globals --
  XsltValue lookup_var(const std::string& name, const XEnvPtr& env) {
    for (XEnvPtr e = env; e; e = e->parent) {
      auto it = e->vars.find(name);
      if (it != e->vars.end()) return it->second;
    }
    // Lazy global evaluation (forward references allowed).
    if (!done_globals.count(name)) {
      const XGlobal* best = nullptr;
      for (auto& g : sheet->globals) {
        if (g.name != name) continue;
        if (!best || g.precedence > best->precedence ||
            (g.precedence == best->precedence && g.order > best->order))
          best = &g;
      }
      if (best) {
        if (evaluating_globals.count(name))
          xslt_fail("circular reference to global variable $" + name);
        evaluating_globals.insert(name);
        XsltCtx gctx;
        gctx.node = source_root;
        gctx.current = source_root;
        XsltValue v = eval_var_node(best->node, gctx, global_env);
        evaluating_globals.erase(name);
        done_globals.insert(name);
        global_env->vars[name] = v;
        return v;
      }
    }
    xslt_fail("undefined variable $" + name);
  }
  XsltValue eval_var_node(const std::shared_ptr<XmlNode>& node,
                          const XsltCtx& ctx, const XEnvPtr& env) {
    if (const std::string* sel = find_attr(*node, "select")) {
      ExprPtr e = xslt_checked_expr(*sel, sheet.get(), "variable @select");
      return eval(e, ctx, env);
    }
    // Content = result-tree fragment.
    auto frag = make_node(NODE_DOCUMENT, "", "", nullptr);
    result_stack.push_back(frag);
    exec_children(*node, ctx, xenv_child(env), false);
    result_stack.pop_back();
    XsltValue v;
    v.type = XsltValue::RTF;
    v.rtf = frag;
    return v;
  }

  // -- expression evaluation --
  XsltValue eval(const ExprPtr& e, const XsltCtx& ctx, const XEnvPtr& env) {
    switch (e->kind) {
      case Expr::LIT_STR: return XsltValue::make_string(e->text);
      case Expr::LIT_NUM: return XsltValue::make_number(e->num);
      case Expr::VAR: return lookup_var(e->text, env);
      case Expr::OR:
        return XsltValue::make_bool(xslt_to_bool(eval(e->kids[0], ctx, env)) ||
                                    xslt_to_bool(eval(e->kids[1], ctx, env)));
      case Expr::AND:
        return XsltValue::make_bool(xslt_to_bool(eval(e->kids[0], ctx, env)) &&
                                    xslt_to_bool(eval(e->kids[1], ctx, env)));
      case Expr::EQ:
      case Expr::NE:
      case Expr::LT:
      case Expr::LE:
      case Expr::GT:
      case Expr::GE:
        return XsltValue::make_bool(
            compare(e->kind, eval(e->kids[0], ctx, env),
                    eval(e->kids[1], ctx, env)));
      case Expr::ADD:
      case Expr::SUB:
      case Expr::MUL:
      case Expr::DIV:
      case Expr::MOD: {
        double a = xslt_to_number(eval(e->kids[0], ctx, env));
        double b = xslt_to_number(eval(e->kids[1], ctx, env));
        double r = e->kind == Expr::ADD ? a + b
                   : e->kind == Expr::SUB ? a - b
                   : e->kind == Expr::MUL ? a * b
                   : e->kind == Expr::DIV ? a / b
                                           : std::fmod(a, b);
        return XsltValue::make_number(r);
      }
      case Expr::NEG:
        return XsltValue::make_number(-xslt_to_number(eval(e->kids[0], ctx, env)));
      case Expr::UNION: {
        XsltValue a = eval(e->kids[0], ctx, env);
        XsltValue b = eval(e->kids[1], ctx, env);
        if (a.type != XsltValue::NODESET || b.type != XsltValue::NODESET)
          xslt_fail("union '|' requires node-set operands, got " +
                    std::string(xslt_type_name(a.type)) + " and " +
                    xslt_type_name(b.type));
        std::vector<NodeRef> all = a.nodes;
        for (auto& r : b.nodes) all.push_back(r);
        return XsltValue::make_nodes(sort_nodes(all));
      }
      case Expr::PATH: {
        std::vector<NodeRef> start;
        if (e->absolute) {
          auto root = root_of(ctx.node);
          if (!root) xslt_fail("absolute path with no document context");
          start.push_back(ref_of(root));
        } else {
          start.push_back(ctx.node);
        }
        return XsltValue::make_nodes(eval_steps(start, e->steps, ctx, env));
      }
      case Expr::FILTER: {
        XsltValue base = eval(e->kids[0], ctx, env);
        if (base.type == XsltValue::RTF)
          xslt_fail("cannot apply path/predicate to a result-tree "
                    "fragment (use msxsl:node-set())");
        if (base.type != XsltValue::NODESET)
          xslt_fail("filter expression requires a node-set, got " +
                    std::string(xslt_type_name(base.type)));
        std::vector<NodeRef> cand =
            apply_predicates(base.nodes, e->preds, ctx, env);
        if (!e->steps.empty()) cand = eval_steps(cand, e->steps, ctx, env);
        return XsltValue::make_nodes(cand);
      }
      case Expr::FUNC:
        return eval_function(e, ctx, env);
    }
    xslt_fail("internal: unhandled expression kind");
  }
  bool compare(Expr::Kind k, const XsltValue& a, const XsltValue& b) {
    auto cmp_num = [&](double x, double y) {
      switch (k) {
        case Expr::EQ: return x == y;
        case Expr::NE: return x != y;
        case Expr::LT: return x < y;
        case Expr::LE: return x <= y;
        case Expr::GT: return x > y;
        default: return x >= y;
      }
    };
    bool equality = k == Expr::EQ || k == Expr::NE;
    if (a.type == XsltValue::NODESET || b.type == XsltValue::NODESET) {
      if (a.type == XsltValue::NODESET && b.type == XsltValue::NODESET) {
        for (auto& x : a.nodes)
          for (auto& y : b.nodes) {
            if (equality) {
              bool eq = xslt_string_value(x) == xslt_string_value(y);
              if (k == Expr::EQ ? eq : !eq) return true;
            } else if (cmp_num(xslt_to_number_str(xslt_string_value(x)),
                               xslt_to_number_str(xslt_string_value(y))))
              return true;
          }
        return false;
      }
      const XsltValue& ns = a.type == XsltValue::NODESET ? a : b;
      const XsltValue& other = a.type == XsltValue::NODESET ? b : a;
      bool flip = a.type != XsltValue::NODESET;
      if (other.type == XsltValue::BOOL) {
        bool eq = xslt_to_bool(ns) == other.boolean;
        return k == Expr::EQ ? eq : !eq;
      }
      for (auto& x : ns.nodes) {
        if (equality && other.type == XsltValue::STRING) {
          bool eq = xslt_string_value(x) == other.str;
          if (k == Expr::EQ ? eq : !eq) return true;
        } else {
          double xn = xslt_to_number_str(xslt_string_value(x));
          double on = xslt_to_number(other);
          if (cmp_num(flip ? on : xn, flip ? xn : on)) return true;
        }
      }
      return false;
    }
    if (equality &&
        (a.type == XsltValue::BOOL || b.type == XsltValue::BOOL)) {
      bool eq = xslt_to_bool(a) == xslt_to_bool(b);
      return k == Expr::EQ ? eq : !eq;
    }
    if (equality && a.type == XsltValue::STRING &&
        b.type == XsltValue::STRING) {
      bool eq = xslt_to_string(a) == xslt_to_string(b);
      return k == Expr::EQ ? eq : !eq;
    }
    return cmp_num(xslt_to_number(a), xslt_to_number(b));
  }
  XsltValue eval_function(const ExprPtr& e, const XsltCtx& ctx,
                          const XEnvPtr& env);
  std::string eval_avt(const std::string& s, const XsltCtx& ctx,
                       const XEnvPtr& env) {
    std::string out;
    size_t i = 0;
    while (i < s.size()) {
      if (s[i] == '{') {
        if (i + 1 < s.size() && s[i + 1] == '{') { out += '{'; i += 2; continue; }
        size_t close = std::string::npos;
        char q = 0;
        int depth = 0;
        for (size_t j = i + 1; j < s.size(); ++j) {
          char c = s[j];
          if (q) { if (c == q) q = 0; }
          else if (c == '\'' || c == '"') q = c;
          else if (c == '{') ++depth;
          else if (c == '}') {
            if (depth == 0) { close = j; break; }
            --depth;
          }
        }
        if (close == std::string::npos)
          xslt_fail("unterminated attribute value template '" + s + "'");
        ExprPtr ex = xslt_checked_expr(s.substr(i + 1, close - i - 1),
                                       sheet.get(), "attribute value template");
        out += xslt_to_string(eval(ex, ctx, env));
        i = close + 1;
      } else if (s[i] == '}') {
        if (i + 1 < s.size() && s[i + 1] == '}') { out += '}'; i += 2; continue; }
        xslt_fail("unmatched '}' in attribute value template '" + s + "'");
      } else {
        out += s[i++];
      }
    }
    return out;
  }
  ExprPtr checked(const std::string& s, const std::string& where) {
    return xslt_checked_expr(s, sheet.get(), where);
  }
  XsltValue eval_select(const XmlNode& inst, const char* attr_name,
                        const XsltCtx& ctx, const XEnvPtr& env,
                        const char* dflt = nullptr) {
    const std::string* sel = find_attr(inst, attr_name);
    std::string expr = sel ? *sel : (dflt ? dflt : "");
    if (expr.empty())
      xslt_fail("xsl:" + xslt_local(inst.name) + " requires attribute '" +
                attr_name + "'");
    return eval(checked(expr, "xsl:" + xslt_local(inst.name)), ctx, env);
  }

  // -- pattern matching --
  bool pattern_step_matches(const XStep& st, const NodeRef& r,
                            const XsltCtx& ctx) {
    if (!test_matches(st, r)) return false;
    if (st.preds.empty()) return true;
    // Context list: siblings (or attributes) matching the node test.
    std::vector<NodeRef> cand;
    if (r.is_attr && r.attr_owner) {
      for (auto& a : r.attr_owner->attrs) {
        NodeRef ar = ref_attr(r.attr_owner, a.first);
        if (test_matches(st, ar)) cand.push_back(ar);
      }
    } else if (r.node) {
      auto p = r.node->parent.lock();
      if (p) {
        for (auto& c : p->children)
          if (test_matches(st, ref_of(c))) cand.push_back(ref_of(c));
      } else {
        cand.push_back(r);
      }
    }
    long pos = 1;
    for (size_t k = 0; k < cand.size(); ++k)
      if (same_node(cand[k], r)) pos = (long)k + 1;
    XsltCtx c = ctx;
    c.node = r;
    c.pos = pos;
    c.size = (long)cand.size();
    if (c.size == 0) c.size = 1;
    for (auto& pred : st.preds) {
      XsltValue v = eval(pred, c, global_env);
      bool keep = v.type == XsltValue::NUMBER ? v.num == (double)pos
                                              : xslt_to_bool(v);
      if (!keep) return false;
    }
    return true;
  }
  bool pattern_matches_from(const XPattern& pat, size_t idx,
                            const NodeRef& r, const XsltCtx& ctx) {
    if (!pattern_step_matches(pat.steps[idx], r, ctx)) return false;
    int sep = pat.seps[idx];
    if (idx == 0) {
      if (sep == 3) {  // absolute: parent must be the document
        if (r.is_attr) return false;
        auto p = r.node ? r.node->parent.lock() : nullptr;
        return p && p->type == NODE_DOCUMENT;
      }
      return true;
    }
    // Find the parent/ancestor that must match the previous step.
    std::vector<NodeRef> parents;
    if (r.is_attr) {
      if (r.attr_owner) parents.push_back(ref_of(r.attr_owner));
    } else if (r.node) {
      if (auto p = r.node->parent.lock()) parents.push_back(ref_of(p));
    }
    if (sep == 1) {  // child separator: immediate parent only
      return !parents.empty() &&
             pattern_matches_from(pat, idx - 1, parents[0], ctx);
    }
    // descendant separator: any ancestor
    std::vector<NodeRef> ancestors = parents;
    if (!ancestors.empty() && !ancestors[0].is_attr && ancestors[0].node) {
      for (auto p = ancestors[0].node->parent.lock(); p;
           p = p->parent.lock())
        ancestors.push_back(ref_of(p));
    }
    for (auto& a : ancestors)
      if (pattern_matches_from(pat, idx - 1, a, ctx)) return true;
    return false;
  }
  bool pattern_matches(const XPattern& pat, const NodeRef& r,
                       const XsltCtx& ctx) {
    if (pat.root_only)
      return !r.is_attr && r.node && r.node->type == NODE_DOCUMENT;
    return pattern_matches_from(pat, pat.steps.size() - 1, r, ctx);
  }

  // -- result construction --
  void append_result(const std::shared_ptr<XmlNode>& n) {
    if (++result_nodes > 2000000)
      xslt_fail("result tree exceeds 2000000 nodes (runaway stylesheet?)");
    auto& container = result_stack.back();
    if (n->type == NODE_TEXT && !container->children.empty() &&
        container->children.back()->type == NODE_TEXT &&
        container->children.back()->raw_text == n->raw_text) {
      container->children.back()->value += n->value;
      return;
    }
    n->parent = container;
    container->children.push_back(n);
  }
  void append_text(const std::string& s, bool raw = false) {
    if (s.empty()) return;
    auto n = make_node(NODE_TEXT, "", s, nullptr);
    n->raw_text = raw;
    append_result(n);
  }
  void add_result_attribute(const std::string& name,
                            const std::string& value) {
    auto& container = result_stack.back();
    if (container->type != NODE_ELEMENT) {
      log_line("msxml xslt: attribute '" + name +
               "' added outside a result element, ignored");
      return;
    }
    if (!container->children.empty()) {
      log_line("msxml xslt: attribute '" + name +
               "' added after child content, ignored (XSLT recovery)");
      return;
    }
    set_attr(*container, name, value);
  }
  void copy_node_deep(const NodeRef& r) {
    if (r.is_attr) {
      add_result_attribute(r.attr_name, attr_value(r));
      return;
    }
    if (!r.node) return;
    if (r.node->type == NODE_DOCUMENT) {
      for (auto& c : r.node->children) copy_node_deep(ref_of(c));
      return;
    }
    auto c = clone_tree(r.node, true);
    set_doc_recursive(c, nullptr);
    append_result(c);
  }

  // -- template execution --
  void exec_children(const XmlNode& parent, const XsltCtx& ctx,
                     const XEnvPtr& env, bool xml_space_preserve);
  void exec_instruction(const std::shared_ptr<XmlNode>& inst,
                        const XsltCtx& ctx, const XEnvPtr& env,
                        bool xml_space_preserve);
  void apply_to_nodes(std::vector<NodeRef> nodes, const std::string& mode,
                      const std::map<std::string, XsltValue>& params,
                      const XsltCtx& ctx, const XEnvPtr& env,
                      int precedence_below);
  void exec_template(const XTemplate& t, const XsltCtx& ctx,
                     const std::map<std::string, XsltValue>& params);
  std::vector<NodeRef> sort_with_specs(
      std::vector<NodeRef> nodes,
      const std::vector<std::shared_ptr<XmlNode>>& sort_insts,
      const XsltCtx& ctx, const XEnvPtr& env);
};

std::string xslt_format_number(double v, const std::string& pattern) {
  // DecimalFormat subset: prefix/suffix literals (quoted with '),
  // # 0 . , % and permille, ';' negative subpattern, grouping.
  std::string pos_pat = pattern, neg_pat;
  bool has_neg = false;
  {
    bool q = false;
    for (size_t i = 0; i < pattern.size(); ++i) {
      if (pattern[i] == '\'') q = !q;
      else if (pattern[i] == ';' && !q) {
        pos_pat = pattern.substr(0, i);
        neg_pat = pattern.substr(i + 1);
        has_neg = true;
        break;
      }
    }
  }
  bool neg = v < 0 || (v == 0 && std::signbit(v));
  std::string pat = (neg && has_neg) ? neg_pat : pos_pat;
  if (std::isnan(v)) return "NaN";
  if (std::isinf(v)) return neg ? "-Infinity" : "Infinity";
  double mag = std::fabs(v);
  std::string prefix, suffix, core;
  bool in_core = false, core_done = false;
  for (size_t i = 0; i < pat.size(); ++i) {
    char c = pat[i];
    if (c == '\'') {
      if (i + 1 < pat.size() && pat[i + 1] == '\'') {
        (core_done ? suffix : prefix) += '\'';
        ++i;
        continue;
      }
      size_t close = pat.find('\'', i + 1);
      if (close == std::string::npos)
        xslt_fail("unterminated quote in format-number pattern '" + pattern + "'");
      (core_done ? suffix : prefix) += pat.substr(i + 1, close - i - 1);
      i = close;
      continue;
    }
    if (c == '#' || c == '0' || c == '.' || c == ',') {
      if (core_done)
        xslt_fail("unsupported format-number pattern '" + pattern + "'");
      in_core = true;
      core += c;
    } else if (c == '%' || (u8)c == 0xE2 /* permille lead byte */) {
      // % multiplies by 100, permille (U+2030) by 1000; symbol is literal.
      if (c == '%') {
        mag *= 100;
        (in_core ? suffix : prefix) += '%';
        if (in_core) core_done = true;
      } else {
        if (pat.compare(i, 3, "\xE2\x80\xB0") != 0)
          xslt_fail("unsupported character in format-number pattern '" +
                    pattern + "'");
        mag *= 1000;
        (in_core ? suffix : prefix) += "\xE2\x80\xB0";
        if (in_core) core_done = true;
        i += 2;
      }
    } else if (c == 'E') {
      xslt_fail("format-number exponent patterns are not supported");
    } else {
      (in_core ? suffix : prefix) += c;
      if (in_core) core_done = true;
    }
  }
  if (core.empty())
    xslt_fail("format-number pattern '" + pattern + "' has no digits");
  std::string int_pat = core, frac_pat;
  size_t dot = core.find('.');
  if (dot != std::string::npos) {
    int_pat = core.substr(0, dot);
    frac_pat = core.substr(dot + 1);
  }
  long grouping = 0;
  size_t comma = int_pat.find_last_of(',');
  if (comma != std::string::npos)
    grouping = (long)(int_pat.size() - comma - 1);
  long min_int = 0;
  for (char c : int_pat)
    if (c == '0') ++min_int;
  long min_frac = 0, max_frac = 0;
  for (char c : frac_pat) {
    if (c == '0') { ++min_frac; ++max_frac; }
    else if (c == '#') ++max_frac;
  }
  char buf[128];
  snprintf(buf, sizeof(buf), "%.*f", (int)max_frac, mag);
  std::string num = buf;
  std::string int_part = num, frac_part;
  size_t ndot = num.find('.');
  if (ndot != std::string::npos) {
    int_part = num.substr(0, ndot);
    frac_part = num.substr(ndot + 1);
  }
  while ((long)frac_part.size() > min_frac && !frac_part.empty() &&
         frac_part.back() == '0')
    frac_part.pop_back();
  while ((long)int_part.size() < min_int) int_part = "0" + int_part;
  if (grouping > 0 && (long)int_part.size() > grouping) {
    std::string grouped;
    long first = (long)int_part.size() % grouping;
    if (first == 0) first = grouping;
    grouped = int_part.substr(0, (size_t)first);
    for (size_t i = (size_t)first; i < int_part.size(); i += (size_t)grouping)
      grouped += "," + int_part.substr(i, (size_t)grouping);
    int_part = grouped;
  }
  std::string out = prefix;
  if (neg && !has_neg) out = "-" + out;
  out += int_part;
  if (!frac_part.empty() || min_frac > 0) out += "." + frac_part;
  out += suffix;
  return out;
}

XsltValue XEngine::eval_function(const ExprPtr& e, const XsltCtx& ctx,
                                 const XEnvPtr& env) {
  const std::string& name = e->text;
  std::string local = xslt_local(name);
  auto argc = [&](size_t lo, size_t hi) {
    if (e->kids.size() < lo || e->kids.size() > hi)
      xslt_fail("function " + name + "() called with " +
                std::to_string(e->kids.size()) + " arguments");
  };
  auto arg = [&](size_t k) { return eval(e->kids[k], ctx, env); };
  auto arg_nodes = [&](size_t k) {
    XsltValue v = arg(k);
    if (v.type != XsltValue::NODESET)
      xslt_fail("function " + name + "() requires a node-set argument");
    return v.nodes;
  };
  if (local == "node-set" && !xslt_prefix(name).empty()) {
    argc(1, 1);
    XsltValue v = arg(0);
    if (v.type == XsltValue::NODESET) return v;
    if (v.type == XsltValue::RTF) {
      // The node-set contains the fragment root node, so /x selects
      // the fragment's top-level elements.
      if (!v.rtf) return XsltValue::make_nodes({});
      return XsltValue::make_nodes({ref_of(v.rtf)});
    }
    xslt_fail("msxsl:node-set() requires a result-tree fragment");
  }
  if (name == "position") { argc(0, 0); return XsltValue::make_number((double)ctx.pos); }
  if (name == "last") { argc(0, 0); return XsltValue::make_number((double)ctx.size); }
  if (name == "current") {
    argc(0, 0);
    return XsltValue::make_nodes({ctx.current});
  }
  if (name == "count") { argc(1, 1); return XsltValue::make_number((double)arg_nodes(0).size()); }
  if (name == "id") {
    argc(1, 1);
    (void)arg(0);
    // No DTD ID typing in this DOM: per XPath, no ID attributes exist.
    return XsltValue::make_nodes({});
  }
  if (name == "string") {
    argc(0, 1);
    if (e->kids.empty())
      return XsltValue::make_string(xslt_string_value(ctx.node));
    return XsltValue::make_string(xslt_to_string(arg(0)));
  }
  if (name == "number") {
    argc(0, 1);
    if (e->kids.empty())
      return XsltValue::make_number(
          xslt_to_number_str(xslt_string_value(ctx.node)));
    return XsltValue::make_number(xslt_to_number(arg(0)));
  }
  if (name == "boolean") { argc(1, 1); return XsltValue::make_bool(xslt_to_bool(arg(0))); }
  if (name == "not") { argc(1, 1); return XsltValue::make_bool(!xslt_to_bool(arg(0))); }
  if (name == "true") { argc(0, 0); return XsltValue::make_bool(true); }
  if (name == "false") { argc(0, 0); return XsltValue::make_bool(false); }
  if (name == "concat") {
    if (e->kids.size() < 2) xslt_fail("concat() requires 2+ arguments");
    std::string out;
    for (size_t k = 0; k < e->kids.size(); ++k) out += xslt_to_string(arg(k));
    return XsltValue::make_string(out);
  }
  if (name == "starts-with" || name == "contains") {
    argc(2, 2);
    std::string a = xslt_to_string(arg(0)), b = xslt_to_string(arg(1));
    return XsltValue::make_bool(name == "starts-with"
                                    ? a.rfind(b, 0) == 0
                                    : a.find(b) != std::string::npos);
  }
  if (name == "substring-before" || name == "substring-after") {
    argc(2, 2);
    std::string a = xslt_to_string(arg(0)), b = xslt_to_string(arg(1));
    if (b.empty()) return XsltValue::make_string("");
    size_t p = a.find(b);
    if (p == std::string::npos) return XsltValue::make_string("");
    return XsltValue::make_string(name == "substring-before"
                                      ? a.substr(0, p)
                                      : a.substr(p + b.size()));
  }
  if (name == "substring") {
    argc(2, 3);
    std::string a = xslt_to_string(arg(0));
    double start = xslt_to_number(arg(1));
    // XPath works in characters; operate on codepoints via UTF-16 units
    // is wrong for astral planes, so decode codepoints.
    std::vector<std::string> chars;
    for (size_t i = 0; i < a.size();) {
      u32 cp = 0;
      size_t n = utf8_decode(a, i, &cp);
      if (!n) n = 1;
      chars.push_back(a.substr(i, n));
      i += n;
    }
    double from = std::floor(start + 0.5);
    double to = 1e18;
    if (e->kids.size() == 3) {
      double len = xslt_to_number(arg(2));
      to = from + std::floor(len + 0.5);
    }
    std::string out;
    for (size_t k = 0; k < chars.size(); ++k) {
      double pos = (double)k + 1;
      if (pos >= from && pos < to) out += chars[k];
    }
    return XsltValue::make_string(out);
  }
  if (name == "string-length") {
    argc(0, 1);
    std::string a = e->kids.empty() ? xslt_string_value(ctx.node)
                                    : xslt_to_string(arg(0));
    long n = 0;
    for (size_t i = 0; i < a.size();) {
      u32 cp = 0;
      size_t adv = utf8_decode(a, i, &cp);
      i += adv ? adv : 1;
      ++n;
    }
    return XsltValue::make_number((double)n);
  }
  if (name == "normalize-space") {
    argc(0, 1);
    std::string a = e->kids.empty() ? xslt_string_value(ctx.node)
                                    : xslt_to_string(arg(0));
    std::string out;
    bool pending_ws = false;
    for (char c : a) {
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
        pending_ws = !out.empty();
      } else {
        if (pending_ws) out += ' ';
        pending_ws = false;
        out += c;
      }
    }
    return XsltValue::make_string(out);
  }
  if (name == "translate") {
    argc(3, 3);
    std::string a = xslt_to_string(arg(0));
    std::string from = xslt_to_string(arg(1));
    std::string to = xslt_to_string(arg(2));
    auto split_cp = [](const std::string& s) {
      std::vector<std::string> v;
      for (size_t i = 0; i < s.size();) {
        u32 cp = 0;
        size_t n = utf8_decode(s, i, &cp);
        if (!n) n = 1;
        v.push_back(s.substr(i, n));
        i += n;
      }
      return v;
    };
    auto ac = split_cp(a), fc = split_cp(from), tc = split_cp(to);
    std::string out;
    for (auto& ch : ac) {
      size_t idx = fc.size();
      for (size_t k = 0; k < fc.size(); ++k)
        if (fc[k] == ch) { idx = k; break; }
      if (idx == fc.size()) out += ch;
      else if (idx < tc.size()) out += tc[idx];
      // else deleted
    }
    return XsltValue::make_string(out);
  }
  if (name == "name" || name == "local-name" || name == "namespace-uri") {
    argc(0, 1);
    NodeRef r = ctx.node;
    if (!e->kids.empty()) {
      auto nodes = arg_nodes(0);
      if (nodes.empty()) return XsltValue::make_string("");
      r = nodes.front();
    }
    std::string qname = r.is_attr ? r.attr_name
                        : r.node && (r.node->type == NODE_ELEMENT ||
                                     r.node->type == NODE_PI)
                            ? r.node->name
                            : std::string();
    if (name == "name") return XsltValue::make_string(qname);
    if (name == "local-name")
      return XsltValue::make_string(xslt_local(qname));
    // namespace-uri: resolve prefix via xmlns declarations on ancestors.
    std::string p = xslt_prefix(qname);
    std::shared_ptr<XmlNode> el =
        r.is_attr ? r.attr_owner
                  : (r.node && r.node->type == NODE_ELEMENT ? r.node
                                                            : nullptr);
    std::string decl = p.empty() ? "xmlns" : "xmlns:" + p;
    for (auto n = el; n; n = n->parent.lock()) {
      if (n->type == NODE_ELEMENT) {
        if (const std::string* v = find_attr(*n, decl))
          return XsltValue::make_string(*v);
      }
    }
    return XsltValue::make_string("");
  }
  if (name == "lang") {
    argc(1, 1);
    std::string want = xslt_to_string(arg(0));
    std::shared_ptr<XmlNode> el =
        ctx.node.is_attr ? ctx.node.attr_owner : ctx.node.node;
    for (auto n = el; n; n = n->parent.lock()) {
      if (n->type == NODE_ELEMENT) {
        if (const std::string* v = find_attr(*n, "xml:lang")) {
          std::string have = *v;
          for (char& c : have) if (c >= 'A' && c <= 'Z') c += 32;
          std::string w = want;
          for (char& c : w) if (c >= 'A' && c <= 'Z') c += 32;
          return XsltValue::make_bool(
              have == w || have.rfind(w + "-", 0) == 0);
        }
      }
    }
    return XsltValue::make_bool(false);
  }
  if (name == "sum") {
    argc(1, 1);
    double total = 0;
    for (auto& r : arg_nodes(0))
      total += xslt_to_number_str(xslt_string_value(r));
    return XsltValue::make_number(total);
  }
  if (name == "floor" || name == "ceiling" || name == "round") {
    argc(1, 1);
    double v = xslt_to_number(arg(0));
    double r = name == "floor" ? std::floor(v)
               : name == "ceiling" ? std::ceil(v)
                                   : std::floor(v + 0.5);
    return XsltValue::make_number(r);
  }
  if (name == "generate-id") {
    argc(0, 1);
    NodeRef r = ctx.node;
    if (!e->kids.empty()) {
      auto nodes = arg_nodes(0);
      if (nodes.empty()) return XsltValue::make_string("");
      r = nodes.front();
    }
    char keybuf[64];
    snprintf(keybuf, sizeof(keybuf), "%p:%s",
             (void*)(r.is_attr ? r.attr_owner.get() : r.node.get()),
             r.is_attr ? r.attr_name.c_str() : "");
    auto it = gen_ids.find(keybuf);
    long id;
    if (it == gen_ids.end()) {
      id = next_gen++;
      gen_ids[keybuf] = id;
    } else {
      id = it->second;
    }
    return XsltValue::make_string("id" + std::to_string(id));
  }
  if (name == "key") {
    argc(2, 2);
    std::string kname = xslt_to_string(arg(0));
    XsltValue vals = arg(1);
    const XKey* key = nullptr;
    for (auto& k : sheet->keys)
      if (k.name == kname) key = &k;
    if (!key) xslt_fail("key('" + kname + "') has no xsl:key definition");
    auto root = root_of(ctx.node);
    char rootbuf[32];
    snprintf(rootbuf, sizeof(rootbuf), "%p", (void*)root.get());
    std::string cache_key = kname + "@" + rootbuf;
    auto cit = key_cache.find(cache_key);
    if (cit == key_cache.end()) {
      std::map<std::string, std::vector<NodeRef>> index;
      std::vector<NodeRef> all;
      if (root) {
        all.push_back(ref_of(root));
        collect_descendants(root, &all);
        // attributes can match key patterns too
        std::vector<NodeRef> with_attrs = all;
        for (auto& r : all)
          if (!r.is_attr && r.node && r.node->type == NODE_ELEMENT)
            for (auto& a : r.node->attrs)
              with_attrs.push_back(ref_attr(r.node, a.first));
        all = with_attrs;
      }
      for (auto& r : all) {
        bool matches = false;
        for (auto& pat : key->patterns)
          if (pattern_matches(pat, r, ctx)) matches = true;
        if (!matches) continue;
        XsltCtx kc = ctx;
        kc.node = r;
        kc.current = r;
        kc.pos = 1;
        kc.size = 1;
        XsltValue use = eval(key->use, kc, global_env);
        if (use.type == XsltValue::NODESET) {
          for (auto& un : use.nodes)
            index[xslt_string_value(un)].push_back(r);
        } else {
          index[xslt_to_string(use)].push_back(r);
        }
      }
      cit = key_cache.emplace(cache_key, std::move(index)).first;
    }
    std::vector<NodeRef> out;
    std::vector<std::string> wanted;
    if (vals.type == XsltValue::NODESET) {
      for (auto& r : vals.nodes) wanted.push_back(xslt_string_value(r));
    } else {
      wanted.push_back(xslt_to_string(vals));
    }
    for (auto& w : wanted) {
      auto iit = cit->second.find(w);
      if (iit != cit->second.end())
        for (auto& r : iit->second) out.push_back(r);
    }
    return XsltValue::make_nodes(sort_nodes(out));
  }
  if (name == "document") {
    argc(1, 2);
    if (e->kids.size() == 2)
      xslt_fail("document() with a second (base node-set) argument is "
                "not supported");
    XsltValue v = arg(0);
    std::vector<std::string> uris;
    if (v.type == XsltValue::NODESET) {
      for (auto& r : v.nodes) uris.push_back(xslt_string_value(r));
    } else {
      uris.push_back(xslt_to_string(v));
    }
    std::vector<NodeRef> out;
    for (auto& uri : uris) {
      if (uri.empty()) {
        // document('') = the stylesheet document itself.
        auto root = root_of(ref_of(sheet->root));
        if (root) out.push_back(ref_of(root));
        continue;
      }
      std::string path = xslt_resolve_href(uri, sheet->base_url);
      auto dit = doc_cache.find(path);
      if (dit == doc_cache.end()) {
        auto doc_node = xslt_load_vfs_document(path, "document()");
        dit = doc_cache.emplace(path, doc_node).first;
      }
      out.push_back(ref_of(dit->second));
    }
    return XsltValue::make_nodes(sort_nodes(out));
  }
  if (name == "format-number") {
    argc(2, 3);
    if (e->kids.size() == 3)
      xslt_fail("format-number() with a named decimal-format is not "
                "supported");
    return XsltValue::make_string(xslt_format_number(
        xslt_to_number(arg(0)), xslt_to_string(arg(1))));
  }
  if (name == "system-property") {
    argc(1, 1);
    std::string p = xslt_to_string(arg(0));
    if (p == "xsl:version") return XsltValue::make_number(1);
    if (p == "xsl:vendor") return XsltValue::make_string("Tiramisu");
    if (p == "xsl:vendor-url") return XsltValue::make_string("");
    return XsltValue::make_string("");
  }
  if (name == "element-available") {
    argc(1, 1);
    std::string p = xslt_to_string(arg(0));
    std::string pre = xslt_prefix(p);
    bool avail = (pre == "xsl" || sheet->xsl_prefixes.count(pre)) &&
                 xslt_is_instruction(xslt_local(p));
    return XsltValue::make_bool(avail);
  }
  if (name == "function-available") {
    argc(1, 1);
    return XsltValue::make_bool(
        xslt_known_function(xslt_to_string(arg(0)), sheet.get()));
  }
  if (name == "unparsed-entity-uri") {
    argc(1, 1);
    (void)arg(0);
    return XsltValue::make_string("");  // no DTD entities exist
  }
  xslt_fail("unsupported XPath function '" + name +
            "()' (extension/script functions are not implemented)");
}

std::vector<NodeRef> XEngine::sort_with_specs(
    std::vector<NodeRef> nodes,
    const std::vector<std::shared_ptr<XmlNode>>& sort_insts,
    const XsltCtx& ctx, const XEnvPtr& env) {
  if (sort_insts.empty()) return nodes;
  struct Keyed {
    NodeRef node;
    std::vector<XsltValue> keys;
    size_t orig;
  };
  std::vector<Keyed> keyed;
  for (size_t k = 0; k < nodes.size(); ++k) {
    Keyed item;
    item.node = nodes[k];
    item.orig = k;
    XsltCtx c = ctx;
    c.node = nodes[k];
    c.current = nodes[k];
    c.pos = (long)k + 1;
    c.size = (long)nodes.size();
    for (auto& si : sort_insts) {
      const std::string* sel = find_attr(*si, "select");
      ExprPtr e = checked(sel ? *sel : ".", "xsl:sort @select");
      item.keys.push_back(eval(e, c, env));
    }
    keyed.push_back(std::move(item));
  }
  std::stable_sort(keyed.begin(), keyed.end(), [&](const Keyed& a,
                                                    const Keyed& b) {
    for (size_t k = 0; k < sort_insts.size(); ++k) {
      const XmlNode& si = *sort_insts[k];
      bool numeric = false;
      if (const std::string* dt = find_attr(si, "data-type"))
        numeric = *dt == "number";
      bool descending = false;
      if (const std::string* ord = find_attr(si, "order"))
        descending = *ord == "descending";
      int cmp = 0;
      if (numeric) {
        double x = xslt_to_number(a.keys[k]);
        double y = xslt_to_number(b.keys[k]);
        bool xnan = std::isnan(x), ynan = std::isnan(y);
        if (xnan && ynan) cmp = 0;
        else if (xnan) cmp = -1;
        else if (ynan) cmp = 1;
        else cmp = x < y ? -1 : x > y ? 1 : 0;
      } else {
        std::string x = xslt_to_string(a.keys[k]);
        std::string y = xslt_to_string(b.keys[k]);
        cmp = x < y ? -1 : x > y ? 1 : 0;
        if (cmp == 0) {
          if (const std::string* co = find_attr(si, "case-order")) {
            // Tie-break only on case differences of otherwise equal text
            // is already handled by byte order; honor explicit order by
            // comparing case-folded then raw.
            if (*co == "upper-first" || *co == "lower-first") {
              // byte order already puts upper before lower
              if (*co == "lower-first") cmp = 0;
            }
          }
        }
      }
      if (cmp != 0) return descending ? cmp > 0 : cmp < 0;
    }
    return a.orig < b.orig;
  });
  std::vector<NodeRef> out;
  for (auto& item : keyed) out.push_back(item.node);
  return out;
}

void XEngine::exec_template(
    const XTemplate& t, const XsltCtx& ctx,
    const std::map<std::string, XsltValue>& params) {
  if (++depth > 1000) {
    --depth;
    xslt_fail("template recursion deeper than 1000 (runaway stylesheet?)");
  }
  XEnvPtr env = xenv_child(global_env);
  // Bind xsl:param children (defaults evaluated in template context).
  for (auto& c : t.node->children) {
    if (!sheet->is_xsl(*c, "param")) continue;
    std::string pname = sheet->req_attr(*c, "name");
    auto pit = params.find(pname);
    if (pit != params.end()) {
      env->vars[pname] = pit->second;
    } else {
      env->vars[pname] = eval_var_node(c, ctx, env);
    }
  }
  XsltCtx tctx = ctx;
  tctx.template_precedence = t.precedence;
  exec_children(*t.node, tctx, env, false);
  --depth;
}

void XEngine::apply_to_nodes(
    std::vector<NodeRef> nodes, const std::string& mode,
    const std::map<std::string, XsltValue>& params, const XsltCtx& ctx,
    const XEnvPtr& env, int precedence_below) {
  (void)env;
  for (size_t k = 0; k < nodes.size(); ++k) {
    XsltCtx c = ctx;
    c.node = nodes[k];
    c.current = nodes[k];
    c.pos = (long)k + 1;
    c.size = (long)nodes.size();
    c.mode = mode;
    const XTemplate* best = nullptr;
    double best_priority = 0;
    for (auto& t : sheet->templates) {
      if (t.mode != mode) continue;
      if (t.precedence >= precedence_below) continue;
      if (t.patterns.empty()) continue;
      for (auto& pat : t.patterns) {
        if (!pattern_matches(pat, nodes[k], c)) continue;
        double pr = t.has_priority ? t.priority : pat.priority;
        if (!best || t.precedence > best->precedence ||
            (t.precedence == best->precedence &&
             (pr > best_priority ||
              (pr == best_priority && t.order > best->order)))) {
          best = &t;
          best_priority = pr;
        }
      }
    }
    if (best) {
      exec_template(*best, c, params);
      continue;
    }
    // Built-in template rules.
    NodeRef r = nodes[k];
    if (r.is_attr) {
      append_text(attr_value(r));
    } else if (r.node &&
               (r.node->type == NODE_DOCUMENT ||
                r.node->type == NODE_ELEMENT)) {
      std::vector<NodeRef> kids;
      for (auto& ch : r.node->children) kids.push_back(ref_of(ch));
      apply_to_nodes(kids, mode, {}, c, env, precedence_below);
    } else if (r.node && (r.node->type == NODE_TEXT ||
                          r.node->type == NODE_CDATA)) {
      append_text(r.node->value);
    }
    // comments / PIs: built-in rule produces nothing
  }
}

std::map<std::string, XsltValue> xslt_collect_with_params(
    XEngine& eng, const XmlNode& inst, const XsltCtx& ctx,
    const XEnvPtr& env) {
  std::map<std::string, XsltValue> params;
  for (auto& c : inst.children) {
    if (!eng.sheet->is_xsl(*c, "with-param")) continue;
    std::string pname = eng.sheet->req_attr(*c, "name");
    params[pname] = eng.eval_var_node(c, ctx, env);
  }
  return params;
}
std::vector<std::shared_ptr<XmlNode>> xslt_collect_sorts(
    XEngine& eng, const XmlNode& inst) {
  std::vector<std::shared_ptr<XmlNode>> sorts;
  for (auto& c : inst.children)
    if (eng.sheet->is_xsl(*c, "sort")) sorts.push_back(c);
  return sorts;
}

std::string xslt_number_instruction(XEngine& eng, const XmlNode& inst,
                                    const XsltCtx& ctx, const XEnvPtr& env);
void XEngine::exec_children(const XmlNode& parent, const XsltCtx& ctx,
                            const XEnvPtr& env, bool xml_space_preserve) {
  for (auto& c : parent.children) {
    bool preserve = xml_space_preserve;
    if (c->type == NODE_ELEMENT) {
      if (const std::string* xs = find_attr(*c, "xml:space")) {
        if (*xs == "preserve") preserve = true;
        else if (*xs == "default") preserve = false;
      }
    }
    if (c->type == NODE_TEXT || c->type == NODE_CDATA) {
      // Stylesheet whitespace stripping: ws-only text nodes are removed
      // unless xml:space="preserve" (xsl:text handled as instruction).
      if (c->type == NODE_TEXT && !preserve && xslt_is_ws_text(c->value))
        continue;
      append_text(c->value);
      continue;
    }
    if (c->type != NODE_ELEMENT) continue;  // comments/PIs in sheet ignored
    if (sheet->is_xsl_any(*c)) {
      std::string inst_local = xslt_local(c->name);
      // Consumed by their parent constructs (template param binding,
      // apply-templates/for-each sort + with-param collection).
      if (inst_local == "param" || inst_local == "sort" ||
          inst_local == "with-param")
        continue;
      exec_instruction(c, ctx, env, preserve);
      continue;
    }
    // Extension element?
    std::string p = xslt_prefix(c->name);
    bool is_ext = !p.empty() && sheet->extension_prefixes.count(p);
    auto nsit = sheet->ns.find(p);
    if (!p.empty() && nsit != sheet->ns.end() && nsit->second == k_msxsl_ns)
      is_ext = true;
    if (is_ext) {
      for (auto& g : c->children) {
        if (sheet->is_xsl(*g, "fallback")) {
          exec_children(*g, ctx, xenv_child(env), preserve);
          goto next_child;
        }
      }
      xslt_fail("unsupported extension element <" + c->name +
                "> (script/extension elements are not implemented)");
    }
    {
      // Literal result element.
      auto el = make_node(NODE_ELEMENT, c->name, "", nullptr);
      append_result(el);
      // use-attribute-sets (xsl:use-attribute-sets or plain on LRE)
      std::string uas;
      for (auto& a : c->attrs)
        if (xslt_local(a.first) == "use-attribute-sets") uas = a.second;
      result_stack.push_back(el);
      if (!uas.empty()) {
        std::string cur;
        for (char ch : uas + " ") {
          if (ch == ' ' || ch == '\t') {
            if (!cur.empty()) {
              auto ait = sheet->attr_sets.find(cur);
              if (ait == sheet->attr_sets.end())
                xslt_fail("use-attribute-sets references unknown "
                          "attribute-set '" + cur + "'");
              for (auto& set_node : ait->second)
                exec_children(*set_node, ctx, xenv_child(env), preserve);
            }
            cur.clear();
          } else cur += ch;
        }
      }
      std::string exclude;
      for (auto& a : c->attrs)
        if (xslt_local(a.first) == "exclude-result-prefixes")
          exclude = a.second;
      for (auto& a : c->attrs) {
        std::string ap = xslt_prefix(a.first);
        if (a.first == "xmlns" || a.first.rfind("xmlns:", 0) == 0) {
          std::string declared = a.first == "xmlns" ? "" : a.first.substr(6);
          if (sheet->xsl_prefixes.count(declared) || declared == "xsl")
            continue;
          auto dit = sheet->ns.find(declared);
          if (dit != sheet->ns.end() && dit->second == k_msxsl_ns) continue;
          if (!exclude.empty() &&
              (" " + exclude + " ").find(" " + declared + " ") !=
                  std::string::npos)
            continue;
          set_attr(*el, a.first, a.second);
          continue;
        }
        if (!ap.empty() && (sheet->xsl_prefixes.count(ap) || ap == "xsl"))
          continue;  // xsl:version etc. are not result attributes
        set_attr(*el, a.first, eval_avt(a.second, ctx, env));
      }
      exec_children(*c, ctx, xenv_child(env), preserve);
      result_stack.pop_back();
    }
  next_child:;
  }
}

void XEngine::exec_instruction(const std::shared_ptr<XmlNode>& inst,
                               const XsltCtx& ctx, const XEnvPtr& env,
                               bool xml_space_preserve) {
  std::string local = xslt_local(inst->name);
  if (local == "param" || local == "with-param" || local == "sort" ||
      local == "when" || local == "otherwise" || local == "fallback") {
    // Handled by their parents; reaching here means misplaced.
    if (local == "fallback") {
      exec_children(*inst, ctx, xenv_child(env), xml_space_preserve);
      return;
    }
    xslt_fail("xsl:" + local + " is not allowed here");
  }
  if (local == "variable") {
    std::string vname = sheet->req_attr(*inst, "name");
    env->vars[vname] = eval_var_node(inst, ctx, env);
    return;
  }
  if (local == "value-of") {
    XsltValue v = eval_select(*inst, "select", ctx, env);
    bool doe = false;
    if (const std::string* d = find_attr(*inst, "disable-output-escaping"))
      doe = *d == "yes";
    append_text(xslt_to_string(v), doe);
    return;
  }
  if (local == "text") {
    bool doe = false;
    if (const std::string* d = find_attr(*inst, "disable-output-escaping"))
      doe = *d == "yes";
    std::string s;
    for (auto& c : inst->children)
      if (c->type == NODE_TEXT || c->type == NODE_CDATA) s += c->value;
    append_text(s, doe);
    return;
  }
  if (local == "apply-templates") {
    XsltValue sel = eval_select(*inst, "select", ctx, env, "child::node()");
    if (sel.type != XsltValue::NODESET)
      xslt_fail("xsl:apply-templates select must be a node-set");
    std::string mode;
    if (const std::string* m = find_attr(*inst, "mode")) mode = *m;
    auto nodes = sort_with_specs(sel.nodes, xslt_collect_sorts(*this, *inst),
                                 ctx, env);
    auto params = xslt_collect_with_params(*this, *inst, ctx, env);
    apply_to_nodes(nodes, mode, params, ctx, env, INT_MAX);
    return;
  }
  if (local == "apply-imports") {
    apply_to_nodes({ctx.node}, ctx.mode, {}, ctx, env,
                   ctx.template_precedence);
    return;
  }
  if (local == "call-template") {
    std::string tname = sheet->req_attr(*inst, "name");
    const XTemplate* best = nullptr;
    for (auto& t : sheet->templates) {
      if (t.name != tname) continue;
      if (!best || t.precedence > best->precedence ||
          (t.precedence == best->precedence && t.order > best->order))
        best = &t;
    }
    if (!best)
      xslt_fail("xsl:call-template references unknown template '" + tname +
                "'");
    auto params = xslt_collect_with_params(*this, *inst, ctx, env);
    exec_template(*best, ctx, params);
    return;
  }
  if (local == "for-each") {
    XsltValue sel = eval_select(*inst, "select", ctx, env);
    if (sel.type != XsltValue::NODESET)
      xslt_fail("xsl:for-each select must be a node-set");
    auto nodes = sort_with_specs(sel.nodes, xslt_collect_sorts(*this, *inst),
                                 ctx, env);
    for (size_t k = 0; k < nodes.size(); ++k) {
      XsltCtx c = ctx;
      c.node = nodes[k];
      c.current = nodes[k];
      c.pos = (long)k + 1;
      c.size = (long)nodes.size();
      exec_children(*inst, c, xenv_child(env), xml_space_preserve);
    }
    return;
  }
  if (local == "if") {
    XsltValue t = eval_select(*inst, "test", ctx, env);
    if (xslt_to_bool(t))
      exec_children(*inst, ctx, xenv_child(env), xml_space_preserve);
    return;
  }
  if (local == "choose") {
    for (auto& c : inst->children) {
      if (sheet->is_xsl(*c, "when")) {
        XsltValue t = eval_select(*c, "test", ctx, env);
        if (xslt_to_bool(t)) {
          exec_children(*c, ctx, xenv_child(env), xml_space_preserve);
          return;
        }
      } else if (sheet->is_xsl(*c, "otherwise")) {
        exec_children(*c, ctx, xenv_child(env), xml_space_preserve);
        return;
      }
    }
    return;
  }
  if (local == "copy") {
    NodeRef r = ctx.node;
    if (r.is_attr) {
      add_result_attribute(r.attr_name, attr_value(r));
      return;
    }
    if (!r.node) return;
    if (r.node->type == NODE_DOCUMENT) {
      exec_children(*inst, ctx, xenv_child(env), xml_space_preserve);
      return;
    }
    if (r.node->type == NODE_ELEMENT) {
      auto el = make_node(NODE_ELEMENT, r.node->name, "", nullptr);
      append_result(el);
      result_stack.push_back(el);
      if (const std::string* uas = find_attr(*inst, "use-attribute-sets")) {
        std::string cur;
        for (char ch : *uas + " ") {
          if (ch == ' ' || ch == '\t') {
            if (!cur.empty()) {
              auto ait = sheet->attr_sets.find(cur);
              if (ait == sheet->attr_sets.end())
                xslt_fail("use-attribute-sets references unknown "
                          "attribute-set '" + cur + "'");
              for (auto& set_node : ait->second)
                exec_children(*set_node, ctx, xenv_child(env),
                              xml_space_preserve);
            }
            cur.clear();
          } else cur += ch;
        }
      }
      exec_children(*inst, ctx, xenv_child(env), xml_space_preserve);
      result_stack.pop_back();
      return;
    }
    // text/comment/PI shallow copy
    append_result(clone_tree(r.node, false));
    return;
  }
  if (local == "copy-of") {
    XsltValue v = eval_select(*inst, "select", ctx, env);
    if (v.type == XsltValue::NODESET) {
      for (auto& r : v.nodes) copy_node_deep(r);
    } else if (v.type == XsltValue::RTF) {
      if (v.rtf)
        for (auto& c : v.rtf->children) copy_node_deep(ref_of(c));
    } else {
      append_text(xslt_to_string(v));
    }
    return;
  }
  if (local == "element") {
    std::string ename = eval_avt(sheet->req_attr(*inst, "name"), ctx, env);
    if (!xpath_name_ok(ename))
      xslt_fail("xsl:element name '" + ename + "' is not a valid QName");
    auto el = make_node(NODE_ELEMENT, ename, "", nullptr);
    append_result(el);
    result_stack.push_back(el);
    if (const std::string* uas = find_attr(*inst, "use-attribute-sets")) {
      std::string cur;
      for (char ch : *uas + " ") {
        if (ch == ' ' || ch == '\t') {
          if (!cur.empty()) {
            auto ait = sheet->attr_sets.find(cur);
            if (ait == sheet->attr_sets.end())
              xslt_fail("use-attribute-sets references unknown "
                        "attribute-set '" + cur + "'");
            for (auto& set_node : ait->second)
              exec_children(*set_node, ctx, xenv_child(env),
                            xml_space_preserve);
          }
          cur.clear();
        } else cur += ch;
      }
    }
    exec_children(*inst, ctx, xenv_child(env), xml_space_preserve);
    result_stack.pop_back();
    return;
  }
  if (local == "attribute") {
    std::string aname = eval_avt(sheet->req_attr(*inst, "name"), ctx, env);
    if (!xpath_name_ok(aname))
      xslt_fail("xsl:attribute name '" + aname + "' is not a valid QName");
    auto frag = make_node(NODE_DOCUMENT, "", "", nullptr);
    result_stack.push_back(frag);
    exec_children(*inst, ctx, xenv_child(env), xml_space_preserve);
    result_stack.pop_back();
    std::string value;
    for (auto& c : frag->children) collect_text(*c, &value);
    add_result_attribute(aname, value);
    return;
  }
  if (local == "comment" || local == "processing-instruction") {
    auto frag = make_node(NODE_DOCUMENT, "", "", nullptr);
    result_stack.push_back(frag);
    exec_children(*inst, ctx, xenv_child(env), xml_space_preserve);
    result_stack.pop_back();
    std::string value;
    for (auto& c : frag->children) collect_text(*c, &value);
    if (local == "comment") {
      if (value.find("--") != std::string::npos)
        xslt_fail("xsl:comment content contains '--'");
      append_result(make_node(NODE_COMMENT, "", value, nullptr));
    } else {
      std::string piname =
          eval_avt(sheet->req_attr(*inst, "name"), ctx, env);
      if (!xpath_name_ok(piname) || ieq(piname, "xml"))
        xslt_fail("xsl:processing-instruction name '" + piname +
                  "' is invalid");
      if (value.find("?>") != std::string::npos)
        xslt_fail("xsl:processing-instruction content contains '?>'");
      append_result(make_node(NODE_PI, piname, value, nullptr));
    }
    return;
  }
  if (local == "number") {
    append_text(xslt_number_instruction(*this, *inst, ctx, env));
    return;
  }
  if (local == "message") {
    auto frag = make_node(NODE_DOCUMENT, "", "", nullptr);
    result_stack.push_back(frag);
    exec_children(*inst, ctx, xenv_child(env), xml_space_preserve);
    result_stack.pop_back();
    std::string value;
    for (auto& c : frag->children) collect_text(*c, &value);
    bool terminate = false;
    if (const std::string* t = find_attr(*inst, "terminate"))
      terminate = *t == "yes";
    if (terminate)
      xslt_fail("xsl:message terminate='yes': " + value);
    log_line("msxml xslt message: " + value);
    return;
  }
  xslt_fail("unsupported XSLT instruction xsl:" + local);
}

// xsl:number
std::string xslt_format_count(long v, const std::string& token) {
  if (token == "A" || token == "a") {
    if (v <= 0) return std::to_string(v);
    std::string out;
    long n = v;
    while (n > 0) {
      --n;
      char c = (char)((token == "A" ? 'A' : 'a') + (n % 26));
      out = std::string(1, c) + out;
      n /= 26;
    }
    return out;
  }
  if (token == "I" || token == "i") {
    if (v <= 0 || v >= 4000) return std::to_string(v);
    static const struct { long v; const char* s; } k_roman[] = {
        {1000, "M"}, {900, "CM"}, {500, "D"}, {400, "CD"}, {100, "C"},
        {90, "XC"}, {50, "L"}, {40, "XL"}, {10, "X"}, {9, "IX"},
        {5, "V"}, {4, "IV"}, {1, "I"}};
    std::string out;
    long n = v;
    for (auto& r : k_roman)
      while (n >= r.v) { out += r.s; n -= r.v; }
    if (token == "i")
      for (char& c : out) c = (char)(c - 'A' + 'a');
    return out;
  }
  // numeric token: "01" = minimum width 2, zero-padded
  std::string out = std::to_string(v);
  if (token.size() > 1 && token[0] == '0')
    while (out.size() < token.size()) out = "0" + out;
  return out;
}
std::string xslt_apply_number_format(const std::vector<long>& counts,
                                     const std::string& format,
                                     const XmlNode& inst) {
  // Split format into prefix / tokens+separators / suffix.
  struct Piece { bool is_token; std::string text; };
  std::vector<Piece> pieces;
  size_t i = 0;
  auto is_token_char = [](char c) {
    return (c >= '0' && c <= '9') || c == 'A' || c == 'a' || c == 'I' ||
           c == 'i';
  };
  while (i < format.size()) {
    if (is_token_char(format[i])) {
      size_t start = i;
      // A token is a run of digits, or a single letter token.
      if (format[i] >= '0' && format[i] <= '9') {
        while (i < format.size() && format[i] >= '0' && format[i] <= '9')
          ++i;
      } else {
        ++i;
      }
      pieces.push_back({true, format.substr(start, i - start)});
    } else {
      size_t start = i;
      while (i < format.size() && !is_token_char(format[i])) ++i;
      pieces.push_back({false, format.substr(start, i - start)});
    }
  }
  std::vector<size_t> token_idx;
  for (size_t k = 0; k < pieces.size(); ++k)
    if (pieces[k].is_token) token_idx.push_back(k);
  if (token_idx.empty())
    xslt_fail("xsl:number format '" + format + "' has no number token");
  std::string grouping_sep;
  long grouping_size = 0;
  if (const std::string* gs = find_attr(inst, "grouping-separator"))
    grouping_sep = *gs;
  if (const std::string* gz = find_attr(inst, "grouping-size"))
    grouping_size = strtol(gz->c_str(), nullptr, 10);
  auto format_one = [&](long v, const std::string& token) {
    std::string s = xslt_format_count(v, token);
    if (grouping_size > 0 && !grouping_sep.empty() &&
        (long)s.size() > grouping_size &&
        s.find_first_not_of("0123456789") == std::string::npos) {
      std::string grouped;
      long first = (long)s.size() % grouping_size;
      if (first == 0) first = grouping_size;
      grouped = s.substr(0, (size_t)first);
      for (size_t k = (size_t)first; k < s.size(); k += (size_t)grouping_size)
        grouped += grouping_sep + s.substr(k, (size_t)grouping_size);
      s = grouped;
    }
    return s;
  };
  std::string out;
  size_t first_tok = token_idx.front();
  size_t last_tok = token_idx.back();
  for (size_t k = 0; k < first_tok; ++k) out += pieces[k].text;
  for (size_t ci = 0; ci < counts.size(); ++ci) {
    if (ci > 0) {
      // separator between tokens (repeat the last separator)
      std::string sep = ".";
      if (token_idx.size() >= 2) {
        size_t a = token_idx[token_idx.size() - 2];
        size_t b = token_idx.back();
        sep.clear();
        for (size_t k = a + 1; k < b; ++k) sep += pieces[k].text;
        if (sep.empty()) sep = ".";
      }
      out += sep;
    }
    size_t tok_piece = token_idx[ci < token_idx.size() ? ci
                                                        : token_idx.size() - 1];
    out += format_one(counts[ci], pieces[tok_piece].text);
  }
  for (size_t k = last_tok + 1; k < pieces.size(); ++k) out += pieces[k].text;
  return out;
}
std::string xslt_number_instruction(XEngine& eng, const XmlNode& inst,
                                    const XsltCtx& ctx, const XEnvPtr& env) {
  std::string format = "1";
  if (const std::string* f = find_attr(inst, "format")) format = *f;
  if (const std::string* v = find_attr(inst, "value")) {
    double num = xslt_to_number(
        eng.eval(eng.checked(*v, "xsl:number @value"), ctx, env));
    if (std::isnan(num)) return "NaN";
    long iv = (long)std::floor(num + 0.5);
    return xslt_apply_number_format({iv}, format, inst);
  }
  std::string level = "single";
  if (const std::string* l = find_attr(inst, "level")) level = *l;
  std::vector<XPattern> count_pats;
  bool has_count = false;
  if (const std::string* c = find_attr(inst, "count")) {
    count_pats = xslt_parse_patterns(*c, eng.sheet.get());
    has_count = true;
  }
  std::vector<XPattern> from_pats;
  bool has_from = false;
  if (const std::string* f = find_attr(inst, "from")) {
    from_pats = xslt_parse_patterns(*f, eng.sheet.get());
    has_from = true;
  }
  auto matches_count = [&](const NodeRef& r) {
    if (has_count) {
      for (auto& pat : count_pats)
        if (eng.pattern_matches(pat, r, ctx)) return true;
      return false;
    }
    // Default: nodes with the same type/name as the context node.
    if (ctx.node.is_attr)
      return r.is_attr && r.attr_name == ctx.node.attr_name;
    if (!ctx.node.node || !r.node || r.is_attr) return false;
    if (ctx.node.node->type == NODE_ELEMENT)
      return r.node->type == NODE_ELEMENT &&
             r.node->name == ctx.node.node->name;
    return r.node->type == ctx.node.node->type;
  };
  auto matches_from = [&](const NodeRef& r) {
    if (!has_from) return false;
    for (auto& pat : from_pats)
      if (eng.pattern_matches(pat, r, ctx)) return true;
    return false;
  };
  // Ancestor-or-self chain, nearest first.
  std::vector<NodeRef> chain;
  chain.push_back(ctx.node);
  for (auto& a : eng.axis_nodes("ancestor", ctx.node)) chain.push_back(a);
  std::vector<long> counts;
  if (level == "single") {
    // Nearest ancestor-or-self matching count; count preceding siblings
    // of that node matching count, plus itself.
    NodeRef target;
    bool found = false;
    for (auto& r : chain) {
      if (matches_from(r)) break;
      if (matches_count(r)) { target = r; found = true; break; }
    }
    if (!found) return xslt_apply_number_format({0}, format, inst);
    long n = 1;
    for (auto& sib : eng.axis_nodes("preceding-sibling", target))
      if (matches_count(sib)) ++n;
    counts = {n};
  } else if (level == "any") {
    long n = 0;
    // Count matching nodes among ancestors-or-self and preceding nodes,
    // stopping at a from match.
    std::vector<NodeRef> preceding =
        eng.axis_nodes("preceding", ctx.node);
    // preceding is nearest-first; walk in document order for from check:
    // a from node bounds the count to nodes after it.
    std::vector<NodeRef> candidates;
    for (auto& r : chain) candidates.push_back(r);
    for (auto& r : preceding) candidates.push_back(r);
    candidates = eng.sort_nodes(candidates);
    bool counting = !has_from;
    for (auto& r : candidates) {
      if (has_from && matches_from(r)) {
        counting = true;
        n = 0;
        continue;
      }
      if (counting && matches_count(r)) ++n;
    }
    counts = {n};
  } else {  // multiple
    // For each ancestor-or-self matching count (outermost first), count
    // its preceding matching siblings + 1. Stop above a from match.
    std::vector<NodeRef> levels;
    for (auto& r : chain) {
      if (matches_from(r)) break;
      if (matches_count(r)) levels.push_back(r);
    }
    std::reverse(levels.begin(), levels.end());
    for (auto& r : levels) {
      long n = 1;
      for (auto& sib : eng.axis_nodes("preceding-sibling", r))
        if (matches_count(sib)) ++n;
      counts.push_back(n);
    }
    if (counts.empty()) counts = {0};
  }
  return xslt_apply_number_format(counts, format, inst);
}

// ---- output serialization ----
bool xslt_is_html_void(const std::string& name) {
  static const char* const k_void[] = {"area", "base", "basefont", "br",
                                       "col", "frame", "hr", "img",
                                       "input", "isindex", "link", "meta",
                                       "param"};
  std::string lower = name;
  for (char& c : lower)
    if (c >= 'A' && c <= 'Z') c += 32;
  for (const char* v : k_void)
    if (lower == v) return true;
  return false;
}
void xslt_serialize_node(const XmlNode& n, const XOutput& out,
                         const std::string& method, int indent_level,
                         std::string* s);
void xslt_serialize_children(const XmlNode& n, const XOutput& out,
                             const std::string& method, int indent_level,
                             std::string* s) {
  bool indent = out.indent && method == "xml";
  bool has_element = false, has_text = false;
  for (auto& c : n.children) {
    if (c->type == NODE_ELEMENT) has_element = true;
    if ((c->type == NODE_TEXT || c->type == NODE_CDATA) &&
        !xslt_is_ws_text(c->value))
      has_text = true;
  }
  bool pretty = indent && has_element && !has_text;
  for (size_t ci = 0; ci < n.children.size(); ++ci) {
    auto& c = n.children[ci];
    if (pretty && !(indent_level < 0 && ci == 0)) {
      *s += "\n";
      s->append((size_t)std::max(indent_level + 1, 0) * 2, ' ');
    }
    xslt_serialize_node(*c, out, method, indent_level + 1, s);
  }
  if (pretty && !n.children.empty() && indent_level >= 0) {
    *s += "\n";
    s->append((size_t)indent_level * 2, ' ');
  }
}
void xslt_serialize_node(const XmlNode& n, const XOutput& out,
                         const std::string& method, int indent_level,
                         std::string* s) {
  switch (n.type) {
    case NODE_DOCUMENT:
      xslt_serialize_children(n, out, method, indent_level - 1, s);
      break;
    case NODE_ELEMENT: {
      *s += '<';
      *s += n.name;
      for (auto& a : n.attrs) {
        *s += ' ';
        *s += a.first;
        bool boolean_attr =
            method == "html" && a.second == a.first &&
            (a.first == "checked" || a.first == "selected" ||
             a.first == "disabled" || a.first == "readonly" ||
             a.first == "multiple" || a.first == "ismap" ||
             a.first == "declare" || a.first == "noresize" ||
             a.first == "nowrap" || a.first == "noshade" ||
             a.first == "compact");
        if (!boolean_attr) {
          *s += "=\"";
          escape_attr(a.second, s);
          *s += '"';
        }
      }
      if (method == "html" && xslt_is_html_void(n.name)) {
        *s += '>';
        break;
      }
      if (n.children.empty() && method == "xml") {
        *s += "/>";
        break;
      }
      *s += '>';
      bool cdata_el = false;
      for (auto& ce : out.cdata_elements)
        if (ce == n.name) cdata_el = true;
      std::string lower = n.name;
      for (char& c : lower)
        if (c >= 'A' && c <= 'Z') c += 32;
      bool raw_html = method == "html" &&
                      (lower == "script" || lower == "style");
      if (cdata_el || raw_html) {
        for (auto& c : n.children) {
          if (c->type == NODE_TEXT || c->type == NODE_CDATA) {
            if (cdata_el) {
              // Split any ]]> in content across CDATA sections.
              std::string v = c->value;
              size_t pos = 0;
              for (;;) {
                size_t hit = v.find("]]>", pos);
                *s += "<![CDATA[";
                *s += v.substr(pos, hit == std::string::npos
                                        ? std::string::npos
                                        : hit - pos + 2);
                *s += "]]>";
                if (hit == std::string::npos) break;
                pos = hit + 2;
              }
            } else {
              *s += c->value;
            }
          } else {
            xslt_serialize_node(*c, out, method, indent_level + 1, s);
          }
        }
      } else {
        xslt_serialize_children(n, out, method, indent_level, s);
      }
      *s += "</";
      *s += n.name;
      *s += '>';
      break;
    }
    case NODE_TEXT:
      if (n.raw_text) *s += n.value;
      else escape_text(n.value, s);
      break;
    case NODE_CDATA:
      if (method == "html") {
        escape_text(n.value, s);
      } else {
        *s += "<![CDATA[";
        *s += n.value;
        *s += "]]>";
      }
      break;
    case NODE_COMMENT:
      *s += "<!--";
      *s += n.value;
      *s += "-->";
      break;
    case NODE_PI:
      *s += "<?";
      *s += n.name;
      if (!n.value.empty()) { *s += ' '; *s += n.value; }
      *s += "?>";
      break;
    default:
      break;
  }
}
std::string xslt_output_method(const XOutput& out,
                               const std::shared_ptr<XmlNode>& result_doc) {
  if (!out.method.empty()) return out.method;
  // Default: html when the root result element is <html> (no prefix).
  for (auto& c : result_doc->children) {
    if (c->type == NODE_ELEMENT) {
      std::string lower = c->name;
      for (char& ch : lower)
        if (ch >= 'A' && ch <= 'Z') ch += 32;
      return lower == "html" ? "html" : "xml";
    }
  }
  return "xml";
}
std::string xslt_serialize_result(const std::shared_ptr<XmlNode>& result_doc,
                                  const XOutput& out,
                                  bool decl_encoding_utf16) {
  std::string method = xslt_output_method(out, result_doc);
  if (method == "text") {
    std::string s;
    for (auto& c : result_doc->children) collect_text(*c, &s);
    return s;
  }
  std::string s;
  if (method == "xml" && !out.omit_decl) {
    s += "<?xml version=\"";
    s += out.version.empty() ? "1.0" : out.version;
    s += "\" encoding=\"";
    if (!out.encoding.empty()) s += out.encoding;
    else s += decl_encoding_utf16 ? "UTF-16" : "UTF-8";
    s += '"';
    if (!out.standalone.empty()) {
      s += " standalone=\"";
      s += out.standalone;
      s += '"';
    }
    s += "?>";
    if (out.indent) s += "\n";
  }
  if (!out.doctype_public.empty() || !out.doctype_system.empty()) {
    for (auto& c : result_doc->children) {
      if (c->type == NODE_ELEMENT) {
        s += "<!DOCTYPE ";
        s += c->name;
        if (!out.doctype_public.empty()) {
          s += " PUBLIC \"";
          s += out.doctype_public;
          s += "\" \"";
          s += out.doctype_system;
          s += '"';
        } else {
          s += " SYSTEM \"";
          s += out.doctype_system;
          s += '"';
        }
        s += '>';
        if (out.indent) s += "\n";
        break;
      }
    }
  }
  xslt_serialize_children(*result_doc, out, method, -1, &s);
  if (out.indent && method == "xml" && !s.empty() && s.back() != '\n')
    s += "\n";
  return s;
}
// Encode a UTF-8 result string to output bytes per xsl:output encoding.
std::string xslt_encode_output(const std::string& utf8,
                               const std::string& encoding) {
  std::string enc = encoding.empty() ? "utf-8" : encoding;
  if (enc == "utf-8") return utf8;
  if (enc == "utf-16") {
    std::vector<u16> w = utf8_to_utf16(utf8);
    std::string out;
    out += (char)0xFF;
    out += (char)0xFE;
    for (u16 c : w) {
      out += (char)(c & 0xFF);
      out += (char)(c >> 8);
    }
    return out;
  }
  // iso-8859-1 / windows-1252 / us-ascii: unrepresentable -> numeric ref
  // is only valid in markup; for text method use '?' (documented).
  std::string out;
  for (size_t i = 0; i < utf8.size();) {
    u32 cp = 0;
    size_t n = utf8_decode(utf8, i, &cp);
    if (!n) { ++i; continue; }
    i += n;
    if (cp < 0x80) out += (char)cp;
    else if (enc != "us-ascii" && cp < 0x100) out += (char)cp;
    else if (enc == "windows-1252") {
      static const u16 k_cp1252[32] = {
          0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
          0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
          0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
          0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178};
      bool found = false;
      for (int k = 0; k < 32; ++k)
        if (k_cp1252[k] == cp) {
          out += (char)(0x80 + k);
          found = true;
        }
      if (!found) out += '?';
    } else {
      out += '?';
    }
  }
  return out;
}

struct XTransformResult {
  std::shared_ptr<DocState> doc;
  std::shared_ptr<XmlNode> doc_node;
  XOutput output;
  std::string text;  // serialized (decl encoding UTF-16 form)
};

void xslt_strip_space_tree(const std::shared_ptr<XmlNode>& n,
                           const XStylesheet& sheet) {
  bool strip = false, preserve = false;
  if (n->type == NODE_ELEMENT) {
    for (auto& e : sheet.strip_space)
      if (e == "*" || e == n->name) strip = true;
    for (auto& e : sheet.preserve_space)
      if (e == "*" || e == n->name) preserve = true;
    if (const std::string* xs = find_attr(*n, "xml:space"))
      if (*xs == "preserve") preserve = true;
  }
  if (strip && !preserve) {
    std::vector<std::shared_ptr<XmlNode>> kept;
    for (auto& c : n->children) {
      if (c->type == NODE_TEXT && xslt_is_ws_text(c->value)) continue;
      kept.push_back(c);
    }
    n->children = kept;
  }
  for (auto& c : n->children) xslt_strip_space_tree(c, sheet);
}

bool xslt_run(const std::shared_ptr<XStylesheet>& sheet,
              const NodeRef& source,
              const std::map<std::string, XsltValue>& params,
              const std::string& start_mode, XTransformResult* result,
              std::string* err) {
  try {
    if (source.is_attr)
      xslt_fail("transform source is an attribute node (not supported)");
    if (!source.node) xslt_fail("transform source is empty");
    // Normalize source to a document node.
    std::shared_ptr<XmlNode> source_doc_node;
    if (source.node->type == NODE_DOCUMENT) {
      source_doc_node = source.node;
    } else {
      auto doc = std::make_shared<DocState>();
      doc->document = make_node(NODE_DOCUMENT, "", "", doc);
      auto clone = clone_tree(source.node, true);
      clone->parent = doc->document;
      set_doc_recursive(clone, doc);
      doc->document->children.push_back(clone);
      source_doc_node = doc->document;
    }
    if (!sheet->strip_space.empty()) {
      auto doc = std::make_shared<DocState>();
      doc->document = make_node(NODE_DOCUMENT, "", "", doc);
      for (auto& c : source_doc_node->children) {
        auto clone = clone_tree(c, true);
        clone->parent = doc->document;
        set_doc_recursive(clone, doc);
        doc->document->children.push_back(clone);
      }
      xslt_strip_space_tree(doc->document, *sheet);
      source_doc_node = doc->document;
    }
    XEngine eng;
    eng.sheet = sheet;
    eng.processor_params = params;
    eng.source_root = ref_of(source_doc_node);
    eng.global_env = std::make_shared<XEnv>();
    for (auto& kv : params) {
      eng.global_env->vars[kv.first] = kv.second;
      eng.done_globals.insert(kv.first);
    }
    auto result_doc = std::make_shared<DocState>();
    result_doc->document = make_node(NODE_DOCUMENT, "", "", result_doc);
    eng.result_stack.push_back(result_doc->document);
    XsltCtx ctx;
    ctx.node = ref_of(source_doc_node);
    ctx.current = ctx.node;
    ctx.mode = start_mode;
    eng.apply_to_nodes({ctx.node}, start_mode, {}, ctx, eng.global_env,
                       INT_MAX);
    eng.result_stack.pop_back();
    result->doc = result_doc;
    result->doc_node = result_doc->document;
    result->output = sheet->output;
    result->text =
        xslt_serialize_result(result_doc->document, sheet->output, true);
    return true;
  } catch (const XsltError& e) {
    *err = e.msg;
    return false;
  }
}
