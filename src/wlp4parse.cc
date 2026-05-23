// WLP4 SLR(1) parser.
// Reads tokens (one per line: "KIND lexeme") from stdin, produces a preorder
// dump of the parse tree on stdout. Grammar / transition / reduction tables
// live in parse_tables.h.

#include <cctype>
#include <deque>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "parse_tables.h"

using std::cerr;
using std::cin;
using std::cout;
using std::deque;
using std::getline;
using std::istringstream;
using std::make_unique;
using std::map;
using std::pair;
using std::stoi;
using std::string;
using std::unique_ptr;
using std::vector;

namespace {

struct Rule {
  string lhs;
  vector<string> rhs;
};

struct TreeNode {
  virtual ~TreeNode() = default;
  virtual void printPreorder() const = 0;
};

struct LeafNode : TreeNode {
  string kind;
  string lexeme;
  LeafNode(string k, string l) : kind(std::move(k)), lexeme(std::move(l)) {}
  void printPreorder() const override {
    cout << kind << " " << lexeme << "\n";
  }
};

struct InternalNode : TreeNode {
  string lhs;
  vector<string> rhs;
  vector<unique_ptr<TreeNode>> children;
  InternalNode(string l, vector<string> r, vector<unique_ptr<TreeNode>> c)
      : lhs(std::move(l)), rhs(std::move(r)), children(std::move(c)) {}
  void printPreorder() const override {
    cout << lhs;
    for (const auto& s : rhs) cout << " " << s;
    cout << "\n";
    for (const auto& ch : children) ch->printPreorder();
  }
};

bool isHeaderLine(const string& line) {
  for (char c : line) {
    if (!std::isspace(static_cast<unsigned char>(c))) return c == '.';
  }
  return false;
}

vector<string> splitWs(const string& line) {
  istringstream iss(line);
  vector<string> out;
  for (string s; iss >> s;) out.push_back(s);
  return out;
}

void loadRules(vector<Rule>& rules) {
  istringstream cfgStream(WLP4_CFG);
  vector<string> cfgLines;
  for (string line; getline(cfgStream, line);) cfgLines.push_back(line);
  size_t i = 0;
  while (i < cfgLines.size() && splitWs(cfgLines[i]).empty()) ++i;
  if (i < cfgLines.size()) {
    auto h = splitWs(cfgLines[i]);
    if (h.size() == 1 && h[0] == ".CFG") ++i;
  }
  while (i < cfgLines.size() && !isHeaderLine(cfgLines[i])) {
    auto toks = splitWs(cfgLines[i]);
    ++i;
    if (toks.empty()) continue;
    Rule r;
    r.lhs = toks[0];
    if (toks.size() >= 2 && toks[1] == ".EMPTY") {
      r.rhs.assign(1, ".EMPTY");
    } else {
      for (size_t k = 1; k < toks.size(); ++k) r.rhs.push_back(toks[k]);
    }
    rules.push_back(std::move(r));
  }
}

void loadTransitions(map<pair<int, string>, int>& out) {
  istringstream stream(WLP4_TRANSITIONS);
  for (string line; getline(stream, line);) {
    auto toks = splitWs(line);
    if (toks.size() < 3) continue;
    if (toks[0][0] == '.') continue;
    int from = stoi(toks[0]);
    string sym = toks[1];
    int to = stoi(toks[2]);
    out[{from, sym}] = to;
  }
}

void loadReductions(map<pair<int, string>, int>& out) {
  istringstream stream(WLP4_REDUCTIONS);
  for (string line; getline(stream, line);) {
    auto toks = splitWs(line);
    if (toks.size() < 3) continue;
    if (toks[0][0] == '.') continue;
    int state = stoi(toks[0]);
    int ruleNum = stoi(toks[1]);
    string tag = toks[2];
    out[{state, tag}] = ruleNum;
  }
}

}  // namespace

int main() {
  cin.tie(nullptr);

  vector<Rule> rules;
  map<pair<int, string>, int> transitions;
  map<pair<int, string>, int> reductions;
  loadRules(rules);
  loadTransitions(transitions);
  loadReductions(reductions);

  deque<pair<string, string>> inputTokens;
  for (string line; getline(cin, line);) {
    auto toks = splitWs(line);
    if (toks.empty()) continue;
    string kind = toks[0];
    string lexeme = toks.size() >= 2 ? toks[1] : "";
    inputTokens.push_back({kind, lexeme});
  }

  deque<string> input;
  deque<pair<string, string>> inputWithLexeme;
  input.push_back("BOF");
  inputWithLexeme.push_back({"BOF", "BOF"});
  for (const auto& p : inputTokens) {
    input.push_back(p.first);
    inputWithLexeme.push_back(p);
  }
  input.push_back("EOF");
  inputWithLexeme.push_back({"EOF", "EOF"});

  vector<int> stateStack;
  stateStack.push_back(0);
  vector<unique_ptr<TreeNode>> treeStack;
  int numRealTokensShifted = 0;

  for (;;) {
    int curState = stateStack.back();
    string lookahead = input.empty() ? ".ACCEPT" : input.front();

    auto itRed = reductions.find({curState, lookahead});
    if (itRed != reductions.end()) {
      int ruleNum = itRed->second;
      const Rule& r = rules.at(static_cast<size_t>(ruleNum));
      size_t nPop = (r.rhs.size() == 1 && r.rhs[0] == ".EMPTY") ? 0 : r.rhs.size();
      vector<unique_ptr<TreeNode>> children;
      for (size_t k = 0; k < nPop; ++k) {
        stateStack.pop_back();
        children.insert(children.begin(), std::move(treeStack.back()));
        treeStack.pop_back();
      }
      treeStack.push_back(make_unique<InternalNode>(r.lhs, r.rhs, std::move(children)));
      stateStack.push_back(transitions[{stateStack.back(), r.lhs}]);
      if (ruleNum == 0 && lookahead == ".ACCEPT") break;
      continue;
    }

    if (input.empty()) {
      cerr << "parse: unexpected end of input after token "
           << (numRealTokensShifted + 1) << "\n";
      return 1;
    }
    string sym = input.front();
    auto itTrans = transitions.find({curState, sym});
    if (itTrans != transitions.end()) {
      input.pop_front();
      auto tok = inputWithLexeme.front();
      inputWithLexeme.pop_front();
      if (sym != "BOF" && sym != "EOF") ++numRealTokensShifted;
      treeStack.push_back(make_unique<LeafNode>(tok.first, tok.second));
      stateStack.push_back(itTrans->second);
      continue;
    }

    cerr << "parse: unexpected token '" << sym << "' (#"
         << (numRealTokensShifted + 1) << ") in state " << curState << "\n";
    return 1;
  }

  if (!treeStack.empty()) {
    TreeNode* root = treeStack.back().get();
    auto* internal = dynamic_cast<InternalNode*>(root);
    if (!internal) {
      root->printPreorder();
      return 0;
    }
    if (internal->children.size() == 3 &&
        dynamic_cast<LeafNode*>(internal->children[0].get()) &&
        dynamic_cast<LeafNode*>(internal->children[2].get())) {
      // children[1] is the real grammar root (procedures); skip synthetic BOF/EOF.
      internal->children[1]->printPreorder();
    } else {
      internal->printPreorder();
    }
  }
  return 0;
}
