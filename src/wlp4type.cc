// WLP4 type-checker.
// Reads a .wlp4i preorder parse tree from stdin, performs semantic analysis,
// and writes an annotated .wlp4ti tree to stdout (expression nonterminals
// carry a ": long" or ": long*" suffix).

#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using std::cerr;
using std::cin;
using std::cout;
using std::getline;
using std::istringstream;
using std::make_unique;
using std::map;
using std::pair;
using std::set;
using std::string;
using std::unique_ptr;
using std::vector;

namespace {

// Centralized type-name constants — issue #5.
const string kTypeLong = "long";
const string kTypeLongPtr = "long*";

const set<string> NONTERMINALS = {
    "start", "procedures", "procedure", "main", "params", "paramlist",
    "type", "dcl", "dcls", "statements", "statement", "test",
    "expr", "term", "factor", "arglist", "lvalue"};

using SymTab = map<string, string>;
using ProcTab = map<string, pair<string, vector<string>>>;

vector<string> split(const string& s) {
  istringstream iss(s);
  vector<string> out;
  for (string t; iss >> t;) out.push_back(t);
  return out;
}

// --- Tree node ---
struct Node {
  bool isTerminal;
  string kind;    // terminal: token kind; rule: lhs
  string lexeme;  // terminal: lexeme
  vector<string> rhs;
  vector<unique_ptr<Node>> children;
  string type;    // for expression nodes: kTypeLong or kTypeLongPtr

  static unique_ptr<Node> makeTerminal(string k, string l) {
    auto n = make_unique<Node>();
    n->isTerminal = true;
    n->kind = std::move(k);
    n->lexeme = std::move(l);
    return n;
  }
  static unique_ptr<Node> makeRule(string lhs, vector<string> r, vector<unique_ptr<Node>> c) {
    auto n = make_unique<Node>();
    n->isTerminal = false;
    n->kind = std::move(lhs);
    n->rhs = std::move(r);
    n->children = std::move(c);
    return n;
  }

  const Node* child(size_t i) const { return children.at(i).get(); }
  Node* child(size_t i) { return children.at(i).get(); }
  size_t numChildren() const { return children.size(); }
};

// --- .wlp4i parser ---
struct Parser {
  vector<string> lines;
  size_t idx = 0;

  void readInput() {
    string l;
    while (getline(cin, l)) lines.push_back(l);
  }

  unique_ptr<Node> parseOne() {
    while (idx < lines.size()) {
      string line = lines[idx++];
      auto toks = split(line);
      if (toks.empty()) continue;
      if (NONTERMINALS.count(toks[0])) {
        string lhs = toks[0];
        vector<string> rhs;
        if (toks.size() >= 2 && toks[1] == ".EMPTY") {
          rhs.push_back(".EMPTY");
        } else {
          for (size_t i = 1; i < toks.size(); ++i) rhs.push_back(toks[i]);
        }
        vector<unique_ptr<Node>> children;
        for (const string& sym : rhs) {
          if (sym == ".EMPTY") continue;
          children.push_back(parseOne());
          if (!children.back()) return nullptr;
        }
        return Node::makeRule(lhs, std::move(rhs), std::move(children));
      }
      string lex = toks.size() >= 2 ? toks[1] : "";
      return Node::makeTerminal(toks[0], lex);
    }
    return nullptr;
  }
};

// --- Semantic analysis helpers ---
// Issue #17 — procedure name in scope for error context.
static string g_curProc;
void reportError(const string& detail) {
  // Issue #17 — keep the canonical "ERROR" token for downstream test harnesses
  // while adding stage + context after it.
  if (!g_curProc.empty()) {
    cerr << "ERROR type in " << g_curProc << "(): " << detail << "\n";
  } else {
    cerr << "ERROR type: " << detail << "\n";
  }
}

string typeFromDcl(const Node* dcl) {
  const Node* typeNode = dcl->child(0);
  return (typeNode->rhs.size() == 1) ? kTypeLong : kTypeLongPtr;
}

string idFromDcl(const Node* dcl) {
  return dcl->child(1)->lexeme;
}

bool isExprNonterminal(const string& lhs) {
  return lhs == "expr" || lhs == "term" || lhs == "factor" || lhs == "lvalue";
}

// Forward decls — issue #9: replace bool* out-param with bool&.
string typecheckExpr(Node* n, const SymTab& symTab, const ProcTab& procTab, bool& err);
string typecheckLvalue(Node* n, const SymTab& symTab, const ProcTab& procTab, bool& err);

// --- typecheckExpr extracted helpers (issue #8) ---

string typecheckExprAddSub(Node* n, const SymTab& symTab, const ProcTab& procTab, bool& err) {
  const string& op = n->rhs[1];
  string l = typecheckExpr(n->child(0), symTab, procTab, err);
  string r = typecheckExpr(n->child(2), symTab, procTab, err);
  if (err) return "";
  if (op == "PLUS") {
    if (l == kTypeLong && r == kTypeLong) { n->type = kTypeLong; return kTypeLong; }
    if (l == kTypeLongPtr && r == kTypeLong) { n->type = kTypeLongPtr; return kTypeLongPtr; }
    if (l == kTypeLong && r == kTypeLongPtr) { n->type = kTypeLongPtr; return kTypeLongPtr; }
  } else {  // MINUS
    if (l == kTypeLong && r == kTypeLong) { n->type = kTypeLong; return kTypeLong; }
    if (l == kTypeLongPtr && r == kTypeLong) { n->type = kTypeLongPtr; return kTypeLongPtr; }
    if (l == kTypeLongPtr && r == kTypeLongPtr) { n->type = kTypeLong; return kTypeLong; }
  }
  err = true;
  return "";
}

string typecheckTermBinop(Node* n, const SymTab& symTab, const ProcTab& procTab, bool& err) {
  string l = typecheckExpr(n->child(0), symTab, procTab, err);
  string r = typecheckExpr(n->child(2), symTab, procTab, err);
  if (err || l != kTypeLong || r != kTypeLong) { err = true; return ""; }
  n->type = kTypeLong;
  return kTypeLong;
}

string typecheckFactorCall(Node* n, const SymTab& symTab, const ProcTab& procTab, bool& err) {
  const auto& r = n->rhs;
  string id = n->child(0)->lexeme;
  auto pit = procTab.find(id);
  if (pit == procTab.end()) {
    if (symTab.count(id)) { err = true; return ""; }  // variable called as fn
    err = true;
    return "";
  }
  vector<string> argTypes;
  if (r.size() == 4) {  // id(arglist)
    const Node* al = n->child(2);
    for (;;) {
      argTypes.push_back(typecheckExpr(const_cast<Node*>(al->child(0)), symTab, procTab, err));
      if (err) return "";
      if (al->rhs.size() == 1) break;
      al = al->child(2);
    }
  }
  if (argTypes != pit->second.second) { err = true; return ""; }
  n->type = pit->second.first;
  return pit->second.first;
}

string typecheckFactor(Node* n, const SymTab& symTab, const ProcTab& procTab, bool& err) {
  const auto& r = n->rhs;
  if (r.size() == 1 && r[0] == "ID") {
    string id = n->child(0)->lexeme;
    auto sit = symTab.find(id);
    if (sit != symTab.end()) {
      n->child(0)->type = sit->second;
      n->type = sit->second;
      return sit->second;
    }
    if (procTab.count(id)) { err = true; return ""; }  // procedure used as value
    err = true;
    return "";
  }
  if (r.size() == 1 && r[0] == "NUM") {
    n->child(0)->type = kTypeLong;
    n->type = kTypeLong;
    return kTypeLong;
  }
  if (r.size() == 1 && r[0] == "NULL") {
    n->child(0)->type = kTypeLongPtr;
    n->type = kTypeLongPtr;
    return kTypeLongPtr;
  }
  if (r.size() == 3 && r[0] == "LPAREN" && r[1] == "expr" && r[2] == "RPAREN") {
    string t = typecheckExpr(n->child(1), symTab, procTab, err);
    n->type = t;
    return t;
  }
  if (r.size() == 2 && r[0] == "AMP") {
    string t = typecheckLvalue(n->child(1), symTab, procTab, err);
    if (err || t != kTypeLong) { err = true; return ""; }
    n->type = kTypeLongPtr;
    return kTypeLongPtr;
  }
  if (r.size() == 2 && r[0] == "STAR") {
    string t = typecheckExpr(n->child(1), symTab, procTab, err);
    if (err || t != kTypeLongPtr) { err = true; return ""; }
    n->type = kTypeLong;
    return kTypeLong;
  }
  if (r.size() == 5 && r[0] == "NEW") {
    string t = typecheckExpr(n->child(3), symTab, procTab, err);
    if (err || t != kTypeLong) { err = true; return ""; }
    n->type = kTypeLongPtr;
    return kTypeLongPtr;
  }
  if (r.size() >= 3 && r[0] == "ID" && r[1] == "LPAREN") {
    if (r.size() == 3) {  // id()
      string id = n->child(0)->lexeme;
      auto pit = procTab.find(id);
      if (pit == procTab.end()) {
        if (symTab.count(id)) { err = true; return ""; }
        err = true;
        return "";
      }
      if (!pit->second.second.empty()) { err = true; return ""; }
      n->type = pit->second.first;
      return pit->second.first;
    }
    return typecheckFactorCall(n, symTab, procTab, err);
  }
  if (r.size() == 3 && r[0] == "GETCHAR") {
    n->type = kTypeLong;
    return kTypeLong;
  }
  return "";
}

string typecheckLvalue(Node* n, const SymTab& symTab, const ProcTab& procTab, bool& err) {
  if (!n || n->isTerminal) return "";
  if (n->kind != "lvalue") return "";
  const auto& r = n->rhs;
  if (r.size() == 1 && r[0] == "ID") {
    string id = n->child(0)->lexeme;
    auto it = symTab.find(id);
    if (it == symTab.end()) { err = true; return ""; }
    string t = it->second;
    n->child(0)->type = t;
    n->type = t;
    return t;
  }
  if (r.size() == 2 && r[0] == "STAR" && r[1] == "factor") {
    string t = typecheckExpr(n->child(1), symTab, procTab, err);
    if (err || t != kTypeLongPtr) { err = true; return ""; }
    n->type = kTypeLong;
    return kTypeLong;
  }
  if (r.size() == 3 && r[0] == "LPAREN" && r[1] == "lvalue" && r[2] == "RPAREN") {
    string t = typecheckLvalue(n->child(1), symTab, procTab, err);
    n->type = t;
    return t;
  }
  return "";
}

string typecheckExpr(Node* n, const SymTab& symTab, const ProcTab& procTab, bool& err) {
  if (!n) return "";
  if (n->isTerminal) {
    if (n->kind == "NUM") { n->type = kTypeLong; return kTypeLong; }
    if (n->kind == "NULL") { n->type = kTypeLongPtr; return kTypeLongPtr; }
    if (n->kind == "ID") {
      auto it = symTab.find(n->lexeme);
      if (it == symTab.end()) { err = true; return ""; }
      n->type = it->second;
      return it->second;
    }
    return "";
  }
  const string& lhs = n->kind;
  const auto& r = n->rhs;
  if (lhs == "expr") {
    if (r.size() == 1 && r[0] == "term") {
      string t = typecheckExpr(n->child(0), symTab, procTab, err);
      n->type = t;
      return t;
    }
    if (r.size() == 3 && (r[1] == "PLUS" || r[1] == "MINUS")) {
      return typecheckExprAddSub(n, symTab, procTab, err);
    }
  }
  if (lhs == "term") {
    if (r.size() == 1 && r[0] == "factor") {
      string t = typecheckExpr(n->child(0), symTab, procTab, err);
      n->type = t;
      return t;
    }
    if (r.size() == 3 && (r[1] == "STAR" || r[1] == "SLASH" || r[1] == "PCT")) {
      return typecheckTermBinop(n, symTab, procTab, err);
    }
  }
  if (lhs == "factor") {
    return typecheckFactor(n, symTab, procTab, err);
  }
  if (lhs == "lvalue") {
    return typecheckLvalue(n, symTab, procTab, err);
  }
  return "";
}

// Typecheck a statements list (recursive for IF/WHILE bodies). Returns false on error.
bool typecheckStatements(Node* statements, const SymTab& symTab, const ProcTab& procTable, bool& err) {
  while (statements && !statements->isTerminal && statements->kind == "statements" && statements->rhs.size() == 2) {
    Node* stmt = statements->child(1);
    const string& head = stmt->rhs[0];
    if (head == "lvalue") {
      string lv = typecheckLvalue(stmt->child(0), symTab, procTable, err);
      string ex = typecheckExpr(stmt->child(2), symTab, procTable, err);
      if (err || lv != ex) return false;
    } else if (head == "IF" || head == "WHILE") {
      Node* testNode = stmt->child(2);
      string t1 = typecheckExpr(testNode->child(0), symTab, procTable, err);
      if (err) return false;
      string t2 = typecheckExpr(testNode->child(2), symTab, procTable, err);
      if (err || t1 != t2) return false;
      if (!typecheckStatements(stmt->child(5), symTab, procTable, err)) return false;
      if (head == "IF" && !typecheckStatements(stmt->child(9), symTab, procTable, err)) return false;
    } else if (head == "PRINTLN" || head == "PUTCHAR") {
      string t = typecheckExpr(stmt->child(2), symTab, procTable, err);
      if (err || t != kTypeLong) return false;
    } else if (head == "DELETE") {
      string t = typecheckExpr(stmt->child(3), symTab, procTable, err);
      if (err || t != kTypeLongPtr) return false;
    }
    statements = statements->child(0);
  }
  return true;
}

// Process procedures: add to table in order (call-before-declaration check), then check each body
bool semanticAnalysis(Node* root) {
  if (!root || root->isTerminal) return false;
  Node* procedures = nullptr;
  if (root->kind == "start") procedures = root->child(1);
  else if (root->kind == "procedures") procedures = root;
  else return false;
  ProcTab procTable;
  vector<Node*> procedureNodes;
  for (Node* p = procedures; p && !p->isTerminal && p->kind == "procedures";) {
    procedureNodes.push_back(p->child(0));
    p = (p->rhs.size() == 2) ? p->child(1) : nullptr;
  }
  bool err = false;
  for (Node* proc : procedureNodes) {
    g_curProc = (proc->kind == "main") ? "wain" : proc->child(1)->lexeme;
    if (proc->kind == "main") {
      if (procTable.count("wain")) { reportError("duplicate wain"); return false; }
      string t1 = typeFromDcl(proc->child(3));
      string t2 = typeFromDcl(proc->child(5));
      proc->child(3)->child(1)->type = t1;
      proc->child(5)->child(1)->type = t2;
      if (idFromDcl(proc->child(3)) == idFromDcl(proc->child(5))) {
        reportError("wain parameters share a name");
        return false;
      }
      if (t2 != kTypeLong) { reportError("wain's second parameter must be long"); return false; }
      procTable["wain"] = {kTypeLong, {t1, t2}};
    } else {
      string name = proc->child(1)->lexeme;
      if (procTable.count(name)) { reportError("duplicate procedure '" + name + "'"); return false; }
      vector<string> paramTypes;
      Node* paramsNode = proc->child(3);
      if (paramsNode->rhs.size() == 1 && paramsNode->rhs[0] == "paramlist") {
        Node* pl = paramsNode->child(0);
        for (;;) {
          paramTypes.push_back(typeFromDcl(pl->child(0)));
          if (pl->rhs.size() == 1) break;
          pl = pl->child(2);
        }
      }
      procTable[name] = {kTypeLong, paramTypes};
    }
    SymTab symTab;
    if (proc->kind == "main") {
      symTab[idFromDcl(proc->child(3))] = typeFromDcl(proc->child(3));
      symTab[idFromDcl(proc->child(5))] = typeFromDcl(proc->child(5));
    } else {
      Node* paramsNode = proc->child(3);
      if (paramsNode->rhs.size() == 1 && paramsNode->rhs[0] == "paramlist") {
        Node* pl = paramsNode->child(0);
        for (;;) {
          Node* dcl = pl->child(0);
          string id = idFromDcl(dcl);
          if (symTab.count(id)) { reportError("duplicate parameter '" + id + "'"); return false; }
          string pt = typeFromDcl(dcl);
          symTab[id] = pt;
          dcl->child(1)->type = pt;
          if (pl->rhs.size() == 1) break;
          pl = pl->child(2);
        }
      }
    }
    int dclsIdx = (proc->kind == "main") ? 8 : 6;
    int stmtsIdx = (proc->kind == "main") ? 9 : 7;
    int retIdx = (proc->kind == "main") ? 11 : 9;
    Node* dcls = proc->child(dclsIdx);
    while (dcls && !dcls->isTerminal && dcls->kind == "dcls" && dcls->rhs.size() >= 5) {
      Node* dcl = dcls->child(1);
      string id = idFromDcl(dcl);
      if (symTab.count(id)) { reportError("duplicate declaration '" + id + "'"); return false; }
      string declType = typeFromDcl(dcl);
      if (dcls->rhs[3] == "NUM") {
        if (declType != kTypeLong) { reportError("integer initializer requires long"); return false; }
        dcls->child(3)->type = kTypeLong;
      } else {
        if (declType != kTypeLongPtr) { reportError("NULL initializer requires long*"); return false; }
        dcls->child(3)->type = kTypeLongPtr;
      }
      symTab[id] = declType;
      dcl->child(1)->type = declType;
      dcls = dcls->child(0);
    }
    Node* statements = proc->child(stmtsIdx);
    if (!typecheckStatements(statements, symTab, procTable, err)) {
      reportError("statement type error");
      return false;
    }
    Node* returnExpr = proc->child(retIdx);
    string retType = typecheckExpr(returnExpr, symTab, procTable, err);
    if (err || retType != kTypeLong) { reportError("return expression must be long"); return false; }
  }
  return true;
}

// --- Print .wlp4ti (preorder, annotate expression nodes) ---
void printTree(const Node* n) {
  if (!n) return;
  if (n->isTerminal) {
    cout << n->kind << ' ' << n->lexeme;
    if (!n->type.empty()) cout << " : " << n->type;
    cout << '\n';
    return;
  }
  cout << n->kind;
  for (const auto& s : n->rhs) cout << ' ' << s;
  if (isExprNonterminal(n->kind) && !n->type.empty()) cout << " : " << n->type;
  cout << '\n';
  for (const auto& c : n->children) printTree(c.get());
}

}  // namespace

int main() {
  cin.tie(nullptr);
  Parser parser;
  parser.readInput();
  unique_ptr<Node> root = parser.parseOne();
  if (!root) {
    reportError("could not parse .wlp4i input");
    return 1;
  }
  if (!semanticAnalysis(root.get())) {
    return 1;
  }
  printTree(root.get());
  cout.flush();
  return 0;
}
