// WLP4 -> AArch64 code generator.
// Reads a .wlp4ti annotated tree from stdin and writes assembly to stdout.
//
// Tree invariants used throughout (see assertions in Node::child via .at()):
//   * Each rule node carries the exact rhs symbols in n->rhs and matching
//     children in n->children.
//   * Expression-class nodes carry their resolved type in n->type
//     (kTypeLong or kTypeLongPtr).
// Structural codegen contract (preserved verbatim from the original pass):
//   A1. Literal pool per-procedure; emitLoadLitPayload records fixups;
//       finalizeLiteralPool() appends dedup .8byte slots, 8-byte aligns pool
//       start, patches `ldr xN, imm` with the byte delta (multiple of 4).
//   A2. Single frame: emitSubSpImm(totalFrameBytes); x29 = sp + belowFpBytes;
//       params at [x29, +0..]; epilogue restores sp.
//   A3. Constants loaded via emitLoadConst; 0 => emitZeroReg (sub xT,xT,xT).
//   A4. Call sites: emitSaveTempsForCall(nf, targetReg) saves only r<nf
//       excluding target; 8-byte slots; emitRestoreTempsAfterCall restores
//       non-x0 first, then result to target, then x0, then pop.

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

using std::cerr;
using std::cin;
using std::cout;
using std::getline;
using std::make_unique;
using std::map;
using std::max;
using std::min;
using std::optional;
using std::ostringstream;
using std::pair;
using std::set;
using std::stable_sort;
using std::stol;
using std::string;
using std::to_string;
using std::unique_ptr;
using std::unordered_map;
using std::vector;

namespace {

// --- Issue #5: type-name constants. ---
const string kTypeLong = "long";
const string kTypeLongPtr = "long*";

// --- Issue #4: named constants for register & frame magic numbers. ---
// stur/ldur on x29 allow a 9-bit signed immediate (-256..255).
constexpr int kFrameOffsetImmMin = -256;
constexpr int kFrameOffsetImmMax = 255;
// Larger aligned byte offsets use separate address computation (ldr / add with temp).
constexpr long kPtrLargeOffsetMax = 32760;
// WLP4 long is 8 bytes; AArch64 ABI requires SP to be 16-byte aligned at calls.
constexpr int kBytesPerLong = 8;
constexpr int kStackAlign = 16;
// Saved x30 + saved x10 (two 8-byte slots, see emitPrologue).
constexpr int kSavedRegBytes = 16;
constexpr int kCalleeSavedBase = 19;   // x19..x27 used as variable promotions
constexpr int kMaxPromotedVars = 9;
constexpr int kArgRegCount = 8;
constexpr int kRegScratchA = 9;
constexpr int kRegScratchB = 10;
constexpr int kRegScratchC = 11;
constexpr int kRegSpillTemp = 12;
constexpr int kRegFp = 29;
constexpr int kRegLr = 30;
constexpr int kScratchBytesAtFrame = 32;
constexpr int kWainParams = 2;

const set<string> NONTERMINALS = {
    "start", "procedures", "procedure", "main", "params", "paramlist", "type",
    "dcl", "dcls", "statements", "statement", "test", "expr", "term", "factor",
    "arglist", "lvalue"};

vector<string> split(const string& s) {
  vector<string> out;
  string cur;
  for (char c : s) {
    if (c == '#' || c == ':') {
      if (!cur.empty()) { out.push_back(cur); cur.clear(); }
      out.emplace_back(1, c);
      if (c == '#') break;
    } else if (isspace(static_cast<unsigned char>(c))) {
      if (!cur.empty()) { out.push_back(cur); cur.clear(); }
    } else {
      cur += c;
    }
  }
  if (!cur.empty()) out.push_back(cur);
  return out;
}

void stripTypeSuffix(vector<string>& toks, string& outType) {
  outType.clear();
  for (size_t i = 0; i < toks.size(); ++i) {
    if (toks[i] == ":") {
      for (size_t j = i + 1; j < toks.size(); ++j) {
        if (!outType.empty()) outType += " ";
        outType += toks[j];
      }
      toks.resize(i);
      return;
    }
  }
}

string mangleUserProc(const string& userName) { return "P" + userName; }

int align16Up(int n) { return (n % kStackAlign == 0) ? n : (n / kStackAlign + 1) * kStackAlign; }

const map<string, const char*> kTestBranch = {
    {"EQ", "eq"}, {"NE", "ne"}, {"LT", "lt"},
    {"LE", "le"}, {"GE", "ge"}, {"GT", "gt"}};

// --- Tree node (issue #11: no mutable memoization fields here anymore). ---
struct Node {
  bool isTerminal;
  string kind, lexeme, type;
  vector<string> rhs;
  vector<unique_ptr<Node>> children;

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

// --- Issue #11: external memoization cache keyed by Node pointer. ---
struct NodeCache {
  optional<pair<bool, long>> isConst;  // (isConst?, folded value)
  optional<bool> isPure;
};
unordered_map<const Node*, NodeCache> g_nodeCache;

struct Parser {
  unique_ptr<Node> parseOne() {
    string line;
    while (getline(cin, line)) {
      auto toks = split(line);
      if (toks.empty()) continue;
      string nodeType;
      stripTypeSuffix(toks, nodeType);
      if (NONTERMINALS.count(toks[0])) {
        string lhs = toks[0];
        vector<string> rhs(toks.begin() + 1, toks.end());
        if (rhs.size() == 1 && rhs[0] == ".EMPTY") rhs.clear();
        vector<unique_ptr<Node>> children;
        for (size_t k = 0; k < rhs.size(); ++k) children.push_back(parseOne());
        auto n = Node::makeRule(lhs, std::move(rhs), std::move(children));
        n->type = nodeType;
        return n;
      }
      string lex;
      if (toks[0] == "NULL" && toks.size() >= 2 && toks[1] == "NULL") lex = "NULL";
      else if (toks.size() >= 2) lex = toks[1];
      auto n = Node::makeTerminal(toks[0], lex);
      n->type = nodeType;
      return n;
    }
    return nullptr;
  }
};

int asmLineSizeBytes(const string& line) {
  if (line.size() < 3) return 0;
  if (line[0] == ' ' && line[1] == ' ' && line[2] != '.') return 4;
  if (line.rfind(".8byte", 0) == 0) return kBytesPerLong;
  return 0;
}

string typeFromDcl(const Node* d) {
  if (!d || d->numChildren() < 1) return kTypeLong;
  const Node* t = d->child(0);
  return (t->rhs.size() == 2) ? kTypeLongPtr : kTypeLong;
}

bool isEmptySt(const Node* n) {
  return !n || n->rhs.empty() || (n->rhs.size() == 1 && n->rhs[0] == ".EMPTY");
}

// --- Constant folding / purity (issue #11: caches in g_nodeCache). ---
bool isPure(const Node* n) {
  if (!n || n->isTerminal) return true;
  auto& slot = g_nodeCache[n].isPure;
  if (slot.has_value()) return *slot;
  bool res = true;
  if (n->kind == "factor") {
    const string& k = n->rhs[0];
    if (k == "GETCHAR" || k == "NEW" || (n->rhs.size() >= 2 && n->rhs[1] == "LPAREN")) res = false;
  }
  if (res) {
    for (const auto& c : n->children) {
      if (!isPure(c.get())) { res = false; break; }
    }
  }
  slot = res;
  return res;
}

bool isConst(const Node* n, long& v) {
  if (!n) return false;
  auto& slot = g_nodeCache[n].isConst;
  if (slot.has_value()) {
    v = slot->second;
    return slot->first;
  }
  bool res = false;
  v = 0;
  if (n->kind == "factor") {
    if (n->rhs[0] == "NUM") { v = stol(n->child(0)->lexeme); res = true; }
    else if (n->rhs[0] == "NULL") { v = 1; res = true; }
    else if (n->rhs[0] == "LPAREN") res = isConst(n->child(1), v);
  } else if (n->kind == "term" || n->kind == "expr") {
    if (n->rhs.size() == 1) {
      res = isConst(n->child(0), v);
    } else if (n->rhs.size() == 3) {
      const string& op = n->rhs[1];
      long v1, v2;
      if (op == "PLUS") {
        if (isConst(n->child(0), v1) && v1 == 0 && isConst(n->child(2), v2)) { v = v2; res = true; }
        else if (isConst(n->child(2), v2) && v2 == 0 && isConst(n->child(0), v1)) { v = v1; res = true; }
        else if (isConst(n->child(0), v1) && isConst(n->child(2), v2)) { v = v1 + v2; res = true; }
      } else if (op == "MINUS") {
        if (isConst(n->child(0), v1) && isConst(n->child(2), v2)) { v = v1 - v2; res = true; }
      } else if (op == "STAR") {
        if (isConst(n->child(2), v2) && v2 == 1 && isConst(n->child(0), v1)) { v = v1; res = true; }
        else if (isConst(n->child(0), v1) && v1 == 1 && isConst(n->child(2), v2)) { v = v2; res = true; }
        else if (isConst(n->child(0), v1) && v1 == 0 && isPure(n->child(2))) { v = 0; res = true; }
        else if (isConst(n->child(2), v2) && v2 == 0 && isPure(n->child(0))) { v = 0; res = true; }
        else if (isConst(n->child(0), v1) && isConst(n->child(2), v2)) { v = v1 * v2; res = true; }
      } else if (op == "SLASH") {
        if (isConst(n->child(0), v1) && isConst(n->child(2), v2) && v2 != 0) { v = v1 / v2; res = true; }
      } else if (op == "PCT") {
        if (isConst(n->child(0), v1) && isConst(n->child(2), v2) && v2 != 0) { v = v1 % v2; res = true; }
      }
    }
  }
  slot = {res, v};
  return res;
}

// --- Issue #14: emit helper using a single ostringstream per call. ---
// Reduces 3+ string-concat chains to one allocation.
template <typename... Ts>
string fmt(Ts&&... parts) {
  ostringstream os;
  (os << ... << parts);
  return os.str();
}

struct CodeGen {
  map<string, int> symTab;
  map<string, string> varType;
  map<string, int> regTab;
  int numLocalsInFrame = 0, numParamsInFrame = 0, labelCounter = 0, structureCounter = 0, totalFrameBytes = 0;
  int belowFpBytes = 0;
  bool literalPoolActive = false;
  vector<string> instBuffer;
  unordered_map<string, int> payloadToId;
  vector<string> idToPayload;

  struct Fixup { string tag; string payload; };
  vector<Fixup> fixups;
  int fixupCounter = 0;

  void emit(const string& instr) { instBuffer.push_back(instr); }
  string freshLabel(const string& prefix) { return prefix + to_string(labelCounter++); }
  int nextStructureId() { return structureCounter++; }
  string labelWithId(const string& prefix, int id) { return prefix + to_string(id); }

  void beginLiteralPool() {
    literalPoolActive = true;
    payloadToId.clear();
    idToPayload.clear();
    instBuffer.clear();
    fixups.clear();
    fixupCounter = 0;
  }
  void endLiteralPool() { literalPoolActive = false; }
  void finalizeLiteralPool();

  string flushBuffer() {
    finalizeLiteralPool();
    ostringstream oss;
    for (const auto& s : instBuffer) oss << s << "\n";
    return oss.str();
  }

  void emitLoadLitPayload(int reg, const string& payload) {
    if (!literalPoolActive) {
      emit(fmt("  ldr x", reg, ", 8"));
      emit("  b 12");
      emit("  .8byte " + payload);
      return;
    }
    if (!payloadToId.count(payload)) {
      payloadToId[payload] = static_cast<int>(idToPayload.size());
      idToPayload.push_back(payload);
    }
    string tag = "PFIX" + to_string(fixupCounter++) + "!";
    emit(fmt("  ldr x", reg, ", ", tag));
    fixups.push_back({tag, payload});
  }
  void emitZeroReg(int reg) {
    emit(fmt("  sub x", reg, ", x", reg, ", x", reg));
  }
  // Avoid 'xzr' and 'x31' in add/br as some linkasm versions reject them.
  void emitMovReg(int dst, int src) {
    if (dst == src) return;
    emitZeroReg(dst);
    emit(fmt("  add x", dst, ", x", dst, ", x", src));
  }
  void emitLoadConst(int reg, long value) {
    if (value == 0) { emitZeroReg(reg); return; }
    emitLoadLitPayload(reg, to_string(value));
  }
  void emitLoadSymbolAddr(int reg, const string& symbol) { emitLoadLitPayload(reg, symbol); }
  void emitSubSpImm(long bytes) {
    emitLoadConst(kRegScratchA, bytes);
    emit(fmt("  sub sp, sp, x", kRegScratchA));
  }
  void emitAddSpImm(long bytes) {
    emitLoadConst(kRegScratchA, bytes);
    emit(fmt("  add sp, sp, x", kRegScratchA));
  }
  void emitCall(const string& symbol) {
    emitLoadSymbolAddr(8, symbol);
    emit("  blr x8");
  }
  int assignRhsSaveOff() const {
    int nToSave = min(static_cast<int>(regTab.size()), kMaxPromotedVars);
    return -(kBytesPerLong * numLocalsInFrame + kSavedRegBytes + kBytesPerLong * nToSave + 8);
  }

  void emitGetcharStub();
  void emitPutcharStub();

  void emitPrologue(int nParams, int numLocals, bool /*isWain*/);
  void emitEpilogue() { emitEpilogueWithoutReturn(); emit("  br x30"); }
  void emitEpilogueWithoutReturn();

  void emitStoreToFrame(int reg, int offset) {
    if (offset >= kFrameOffsetImmMin && offset <= kFrameOffsetImmMax) {
      emit(fmt("  stur x", reg, ", [x29, ", offset, "]"));
    } else {
      emitLoadConst(kRegScratchA, offset);
      emit(fmt("  add x", kRegScratchC, ", x29, x", kRegScratchA));
      emit(fmt("  stur x", reg, ", [x", kRegScratchC, ", 0]"));
    }
  }
  void emitLoadFromFrame(int reg, int offset) {
    if (offset >= kFrameOffsetImmMin && offset <= kFrameOffsetImmMax) {
      emit(fmt("  ldur x", reg, ", [x29, ", offset, "]"));
    } else {
      emitLoadConst(kRegScratchA, offset);
      emit(fmt("  add x", kRegScratchC, ", x29, x", kRegScratchA));
      emit(fmt("  ldur x", reg, ", [x", kRegScratchC, ", 0]"));
    }
  }

  string typeOf(const Node* n) const {
    if (!n) return kTypeLong;
    return n->type.empty() ? kTypeLong : n->type;
  }

  // Codegen entry points.
  void genExpr(const Node* n, int targetReg = 0, int nextFree = 1);
  void genTerm(const Node* n, int targetReg = 0, int nextFree = 1);
  void genFactor(const Node* n, int targetReg = 0, int nextFree = 1);
  void genLvalue(const Node* n, int targetReg = 0);
  void genLvalueAddress(const Node* n, int targetReg = 0);
  void genDcls(const Node* n);
  void genStatements(const Node* n);
  void genStatement(const Node* n);
  void genTest(const Node* n, const string& trueLabel);
  void genInvertedTest(const Node* n, const string& falseLabel);
  bool isPtrOffset(const Node* n, const Node*& outPtr, long& outOff);

  void emitSaveTempsForCall(int nextFree, int excludeReg, vector<int>& outSavedRegs, int& outSaveBytes);
  void emitRestoreTempsAfterCall(const vector<int>& savedRegs, int saveBytes, int targetReg);

  // --- genExpr helpers (issue #6). ---
  void emitPtrAddConst(const Node* ptrChild, long v, int t, int nf);
  void emitPtrSubConst(const Node* ptrChild, long v, int t, int nf);
  void emitGenericAddSub(const Node* n, const string& op, const string& tL,
                         const string& tR, int t, int nf);

  // --- genTerm helpers (issue #7). ---
  void emitGenericMulDivMod(const Node* n, const string& op, int t, int nf);

  // --- genFactor helpers (issue #7). ---
  void emitFactorStar(const Node* n, int t, int nf);
  void emitFactorCall(const Node* n, int t, int nf);
  void emitFactorNew(const Node* n, int t, int nf);
};

void CodeGen::emitGetcharStub() {
  string eofL = freshLabel("getcharEOF");
  emitSubSpImm(16);
  emit("  stur x30, [sp, 0]");
  emitLoadConst(kRegScratchC, 0xc000000000010000ULL);
  emit(fmt("  ldur x0, [x", kRegScratchC, ", 0]"));
  emitLoadConst(1, -1);
  emit("  cmp x0, x1");
  emit("  b.eq " + eofL);
  emit("  ldur x30, [sp, 0]");
  emitAddSpImm(16);
  emit("  br x30");
  emit(eofL + ":");
  emitLoadConst(0, -1);
  emit("  ldur x30, [sp, 0]");
  emitAddSpImm(16);
  emit("  br x30");
}

void CodeGen::emitPutcharStub() {
  emitSubSpImm(16);
  emit("  stur x30, [sp, 0]");
  emitLoadConst(kRegScratchC, 0xc000000000010008ULL);
  emit(fmt("  stur x0, [x", kRegScratchC, ", 0]"));
  emit("  ldur x30, [sp, 0]");
  emitAddSpImm(16);
  emit("  br x30");
}

void CodeGen::emitPrologue(int nParams, int numLocals, bool /*isWain*/) {
  numLocalsInFrame = numLocals;
  numParamsInFrame = nParams;
  const int localsSize = kBytesPerLong * numLocals;
  const int saveOff = -(localsSize + 8);
  const int linkOff = -(localsSize + kSavedRegBytes);
  int nToSave = min(static_cast<int>(regTab.size()), kMaxPromotedVars);
  belowFpBytes = align16Up(localsSize + kSavedRegBytes + kBytesPerLong * nToSave + kScratchBytesAtFrame);
  totalFrameBytes = align16Up(kBytesPerLong * numParamsInFrame + belowFpBytes);

  emitZeroReg(kRegScratchB);
  emit(fmt("  add x", kRegScratchB, ", x", kRegScratchB, ", x29"));
  if (totalFrameBytes > 0) emitSubSpImm(totalFrameBytes);
  // Standard layout: x29 points to start of params area (sp + belowFpBytes).
  if (belowFpBytes == 0) {
    emitZeroReg(kRegFp);
    emit("  add x29, x29, sp");
  } else {
    emitLoadConst(kRegScratchA, belowFpBytes);
    emit(fmt("  add x29, sp, x", kRegScratchA));
  }
  if (numParamsInFrame > 0) {
    static const char* argRegs[] = {"x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7"};
    for (int i = 0; i < min(numParamsInFrame, kArgRegCount); ++i) {
      emit(fmt("  stur ", argRegs[i], ", [x29, ", kBytesPerLong * i, "]"));
    }
    if (numParamsInFrame > kArgRegCount) {
      int paramsAllocStackArea = align16Up(kBytesPerLong * numParamsInFrame);
      for (int i = kArgRegCount; i < numParamsInFrame; ++i) {
        // Extra parameters from the caller are at [sp_entry + 8*(i-8)].
        // x29 = sp_entry - paramsAllocStackArea. So sp_entry = x29 + paramsAllocStackArea.
        emitLoadFromFrame(kRegScratchC, paramsAllocStackArea + kBytesPerLong * (i - kArgRegCount));
        emitStoreToFrame(kRegScratchC, kBytesPerLong * i);
      }
    }
  }
  emitStoreToFrame(kRegLr, saveOff);
  emitStoreToFrame(kRegScratchB, linkOff);
  for (int i = 0; i < nToSave; ++i) {
    emitStoreToFrame(kCalleeSavedBase + i, -(localsSize + kSavedRegBytes + kBytesPerLong * (i + 1)));
  }
}

void CodeGen::emitEpilogueWithoutReturn() {
  int nToSave = min(static_cast<int>(regTab.size()), kMaxPromotedVars);
  for (int i = 0; i < nToSave; ++i) {
    emitLoadFromFrame(kCalleeSavedBase + i,
                      -(kBytesPerLong * numLocalsInFrame + kSavedRegBytes + kBytesPerLong * (i + 1)));
  }
  emitLoadFromFrame(kRegLr, -(kBytesPerLong * numLocalsInFrame + 8));
  emitLoadFromFrame(kRegScratchB, -(kBytesPerLong * numLocalsInFrame + kSavedRegBytes));
  // Restore sp to caller: x29 = sp_after_sub + belowFpBytes, so
  // sp_before = x29 + (totalFrameBytes - belowFpBytes).
  int paramsAllocated = totalFrameBytes - belowFpBytes;
  if (paramsAllocated > 0) {
    emitLoadConst(kRegScratchA, paramsAllocated);
    emit(fmt("  add sp, x29, x", kRegScratchA));
  } else {
    emitZeroReg(kRegScratchA);
    emit(fmt("  add sp, x29, x", kRegScratchA));
  }
  emitZeroReg(kRegFp);
  emit(fmt("  add x29, x29, x", kRegScratchB));
}

void CodeGen::finalizeLiteralPool() {
  if (idToPayload.empty()) return;
  vector<string>& lines = instBuffer;
  vector<int> addr(lines.size(), 0);
  int cur = 0;
  for (int i = 0; i < static_cast<int>(lines.size()); ++i) {
    addr[i] = cur;
    cur += asmLineSizeBytes(lines[i]);
  }
  // NOP-as-sub pads the instruction stream to 8-byte alignment before .8byte pool entries.
  if ((cur % kBytesPerLong) != 0) {
    lines.push_back(fmt("  sub x", kRegScratchA, ", x", kRegScratchA, ", x", kRegScratchA));
    cur += 4;
  }
  vector<int> pla(idToPayload.size());
  for (size_t i = 0; i < idToPayload.size(); ++i) {
    pla[i] = cur;
    lines.push_back(".8byte " + idToPayload[i]);
    cur += kBytesPerLong;
  }
  unordered_map<string, string> tagToPayload;
  for (const auto& f : fixups) tagToPayload[f.tag] = f.payload;
  for (int i = 0; i < static_cast<int>(lines.size()); ++i) {
    string& l = lines[i];
    size_t pos = l.find("PFIX");
    if (pos == string::npos) continue;
    size_t end = l.find("!", pos);
    if (end == string::npos) continue;
    string tag = l.substr(pos, end - pos + 1);
    auto it = tagToPayload.find(tag);
    if (it == tagToPayload.end()) continue;
    int delta = pla[payloadToId[it->second]] - addr[i];
    l.replace(pos, tag.length(), to_string(delta));
  }
}

void CodeGen::emitSaveTempsForCall(int nf, int ex, vector<int>& sv, int& sb) {
  sv.clear();
  for (int r = 0; r < min(nf, kArgRegCount); ++r) {
    if (r != ex) sv.push_back(r);
  }
  if (sv.empty()) { sb = 0; return; }
  sb = align16Up(kBytesPerLong * static_cast<int>(sv.size()));
  emitSubSpImm(sb);
  for (size_t i = 0; i < sv.size(); ++i) {
    emit(fmt("  stur x", sv[i], ", [sp, ", kBytesPerLong * static_cast<int>(i), "]"));
  }
}

void CodeGen::emitRestoreTempsAfterCall(const vector<int>& sv, int sb, int t) {
  if (sv.empty()) {
    if (t != 0) emitMovReg(t, 0);
    return;
  }
  bool savedX0 = false;
  for (size_t i = 0; i < sv.size(); ++i) {
    if (sv[i] == 0) savedX0 = true;
    else emit(fmt("  ldur x", sv[i], ", [sp, ", kBytesPerLong * static_cast<int>(i), "]"));
  }
  if (t != 0) emitMovReg(t, 0);
  if (savedX0) {
    for (size_t i = 0; i < sv.size(); ++i) {
      if (sv[i] != 0) continue;
      emit(fmt("  ldur x0, [sp, ", kBytesPerLong * static_cast<int>(i), "]"));
      break;
    }
  }
  if (sb > 0) emitAddSpImm(sb);
}

// --- genFactor sub-helpers (issue #7). ---

void CodeGen::emitFactorStar(const Node* n, int t, int nf) {
  const Node* b;
  long o;
  if (isPtrOffset(n->child(1), b, o)) {
    const char* ldOp = (o >= kFrameOffsetImmMin && o <= kFrameOffsetImmMax) ? "ldur" : "ldr";
    int baseReg = (nf < kArgRegCount && nf != t) ? nf : t;
    genExpr(b, baseReg, baseReg + 1);
    emit(fmt("  ", ldOp, " x", t, ", [x", baseReg, ", ", o, "]"));
  } else {
    genFactor(n->child(1), t, nf);
    emit(fmt("  ldur x", t, ", [x", t, ", 0]"));
  }
}

void CodeGen::emitFactorCall(const Node* n, int t, int nf) {
  const auto& r = n->rhs;
  string id = n->child(0)->lexeme;
  vector<const Node*> args;
  if (r.size() == 4) {
    const Node* curr = n->child(2);
    for (;;) {
      args.push_back(curr->child(0));
      if (curr->numChildren() == 3) curr = curr->child(2);
      else break;
    }
  }
  vector<int> sv;
  int sb;
  emitSaveTempsForCall(nf, t, sv, sb);
  int extraArgs = max(0, static_cast<int>(args.size()) - kArgRegCount);
  int stackArgsBytes = align16Up(kBytesPerLong * extraArgs);
  if (stackArgsBytes > 0) {
    emitSubSpImm(stackArgsBytes);
    for (int i = kArgRegCount; i < static_cast<int>(args.size()); ++i) {
      genExpr(args[i], 0, 1);
      emit(fmt("  stur x0, [sp, ", kBytesPerLong * (i - kArgRegCount), "]"));
    }
  }
  for (int i = 0; i < static_cast<int>(args.size()) && i < kArgRegCount; ++i) {
    genExpr(args[i], i, i + 1);
  }
  emitCall(mangleUserProc(id));
  if (stackArgsBytes > 0) emitAddSpImm(stackArgsBytes);
  emitRestoreTempsAfterCall(sv, sb, t);
}

void CodeGen::emitFactorNew(const Node* n, int t, int nf) {
  vector<int> sv;
  int sb;
  emitSaveTempsForCall(nf, t, sv, sb);
  genExpr(n->child(3), 0, 1);
  emitCall("new");
  string k = freshLabel("nok");
  emitZeroReg(kRegScratchA);
  emit("  cmp x0, x9");
  emit("  b.ne " + k);
  emitLoadConst(0, 1);
  emit(k + ":");
  emitRestoreTempsAfterCall(sv, sb, t);
}

void CodeGen::genFactor(const Node* n, int t, int nf) {
  assert(n && !n->rhs.empty());
  const auto& r = n->rhs;
  const string& head = r[0];
  if (head == "NUM") {
    long v = stol(n->child(0)->lexeme);
    if (v == 0) emitZeroReg(t);
    else emitLoadConst(t, v);
  } else if (head == "NULL") {
    emitLoadConst(t, 1);
  } else if (head == "ID" && r.size() == 1) {
    string id = n->child(0)->lexeme;
    auto rit = regTab.find(id);
    if (rit != regTab.end()) emitMovReg(t, rit->second);
    else emitLoadFromFrame(t, symTab.at(id));
  } else if (head == "LPAREN") {
    genExpr(n->child(1), t, nf);
  } else if (head == "GETCHAR") {
    vector<int> sv;
    int sb;
    emitSaveTempsForCall(nf, t, sv, sb);
    emitCall("getchar");
    emitRestoreTempsAfterCall(sv, sb, t);
  } else if (head == "AMP") {
    genLvalueAddress(n->child(1), t);
  } else if (head == "STAR") {
    emitFactorStar(n, t, nf);
  } else if (head == "ID" && r[1] == "LPAREN") {
    emitFactorCall(n, t, nf);
  } else if (head == "NEW") {
    emitFactorNew(n, t, nf);
  }
}

// --- genTerm helpers (issue #7). ---

void CodeGen::emitGenericMulDivMod(const Node* n, const string& op, int t, int nf) {
  int l = t, r2 = nf;
  bool sp = (r2 > 7);
  int aR = sp ? kRegSpillTemp : r2;
  int pNF = sp ? kArgRegCount : nf + 1;
  if (sp) {
    genTerm(n->child(0), l, pNF);
    emitSubSpImm(16);
    emit(fmt("  stur x", l, ", [sp, 0]"));
    genFactor(n->child(2), l, nf);
    emitMovReg(aR, l);
    emit(fmt("  ldur x", l, ", [sp, 0]"));
    emitAddSpImm(16);
  } else {
    genTerm(n->child(0), l, pNF);
    genFactor(n->child(2), aR, pNF);
  }
  if (op == "STAR") {
    emit(fmt("  mul x", t, ", x", l, ", x", aR));
  } else if (op == "SLASH" || op == "PCT") {
    string ok = freshLabel("divok");
    emitZeroReg(kRegScratchA);
    emit(fmt("  cmp x", aR, ", x", kRegScratchA));
    emit("  b.ne " + ok);
    emit(fmt("  br x", kRegScratchA));  // division-by-zero trap
    emit(ok + ":");
    if (op == "SLASH") {
      emit(fmt("  sdiv x", t, ", x", l, ", x", aR));
    } else {
      emit(fmt("  sdiv x", kRegScratchA, ", x", l, ", x", aR));
      emit(fmt("  mul x", kRegScratchB, ", x", kRegScratchA, ", x", aR));
      emit(fmt("  sub x", t, ", x", l, ", x", kRegScratchB));
    }
  }
}

void CodeGen::genTerm(const Node* n, int t, int nf) {
  long v;
  if (isConst(n, v)) {
    if (v == 0) emitZeroReg(t);
    else emitLoadConst(t, v);
    return;
  }
  const auto& r = n->rhs;
  if (r.size() == 1) {
    genFactor(n->child(0), t, nf);
    return;
  }
  const string& op = r[1];
  if (op == "STAR") {
    if (isConst(n->child(2), v) && v == 1) { genTerm(n->child(0), t, nf); return; }
    if (isConst(n->child(0), v) && v == 1) { genFactor(n->child(2), t, nf); return; }
    if (isConst(n->child(2), v) && v == 0 && isPure(n->child(0))) { emitZeroReg(t); return; }
    if (isConst(n->child(0), v) && v == 0 && isPure(n->child(2))) { emitZeroReg(t); return; }
    if (isConst(n->child(2), v) && v == 2) {
      genTerm(n->child(0), t, nf);
      emit(fmt("  add x", t, ", x", t, ", x", t));
      return;
    }
  }
  emitGenericMulDivMod(n, op, t, nf);
}

// --- genExpr helpers (issue #6). ---

// Both helpers preserve the original two-line emit (load const into x9, add/sub
// to t). v==0 short-circuits to no extra instruction; v==1 / v>1 both reduce to
// the same sequence — we keep the branches to mirror the original byte stream.
void CodeGen::emitPtrAddConst(const Node* ptrChild, long v, int t, int nf) {
  genExpr(ptrChild, t, nf);
  if (v == 0) return;
  long bytes = (v == 1) ? kBytesPerLong : v * kBytesPerLong;
  emitLoadConst(kRegScratchA, bytes);
  emit(fmt("  add x", t, ", x", t, ", x", kRegScratchA));
}

void CodeGen::emitPtrSubConst(const Node* ptrChild, long v, int t, int nf) {
  genExpr(ptrChild, t, nf);
  if (v == 0) return;
  long bytes = (v == 1) ? kBytesPerLong : v * kBytesPerLong;
  emitLoadConst(kRegScratchA, bytes);
  emit(fmt("  sub x", t, ", x", t, ", x", kRegScratchA));
}

void CodeGen::emitGenericAddSub(const Node* n, const string& op, const string& tL,
                                const string& tR, int t, int nf) {
  int l = t, r2 = nf;
  bool sp = (r2 > 7);
  int aR = sp ? kRegSpillTemp : r2;
  int pNF = sp ? kArgRegCount : nf + 1;
  if (sp) {
    genExpr(n->child(0), l, pNF);
    emitSubSpImm(16);
    emit(fmt("  stur x", l, ", [sp, 0]"));
    genTerm(n->child(2), l, nf);
    emitMovReg(aR, l);
    emit(fmt("  ldur x", l, ", [sp, 0]"));
    emitAddSpImm(16);
  } else {
    genExpr(n->child(0), l, pNF);
    genTerm(n->child(2), aR, pNF);
  }
  if (op == "PLUS") {
    if (tL == kTypeLong && tR == kTypeLong) {
      emit(fmt("  add x", t, ", x", l, ", x", aR));
    } else {
      int ptrReg = (tL == kTypeLongPtr ? l : aR);
      int longReg = (tL == kTypeLongPtr ? aR : l);
      emitLoadConst(kRegScratchC, kBytesPerLong);
      emit(fmt("  mul x", kRegScratchA, ", x", longReg, ", x", kRegScratchC));
      emit(fmt("  add x", t, ", x", ptrReg, ", x", kRegScratchA));
    }
  } else {  // MINUS
    if (tL == kTypeLong && tR == kTypeLong) {
      emit(fmt("  sub x", t, ", x", l, ", x", aR));
    } else if (tL == kTypeLongPtr && tR == kTypeLong) {
      emitLoadConst(kRegScratchC, kBytesPerLong);
      emit(fmt("  mul x", kRegScratchA, ", x", aR, ", x", kRegScratchC));
      emit(fmt("  sub x", t, ", x", l, ", x", kRegScratchA));
    } else {
      emit(fmt("  sub x", t, ", x", l, ", x", aR));
      emitLoadConst(kRegScratchA, kBytesPerLong);
      emit(fmt("  sdiv x", t, ", x", t, ", x", kRegScratchA));
    }
  }
}

void CodeGen::genExpr(const Node* n, int t, int nf) {
  long v;
  if (isConst(n, v)) {
    if (v == 0) emitZeroReg(t);
    else emitLoadConst(t, v);
    return;
  }
  const auto& r = n->rhs;
  if (r.size() == 1) {
    genTerm(n->child(0), t, nf);
    return;
  }
  const string& op = r[1];
  // a +/- 0  -> a
  if (isConst(n->child(2), v) && v == 0) {
    genExpr(n->child(0), t, nf);
    return;
  }
  // 0 + b -> b
  if (op == "PLUS" && isConst(n->child(0), v) && v == 0) {
    genTerm(n->child(2), t, nf);
    return;
  }
  // x - x => 0  (only the trivial ID == ID case the original handles).
  if (op == "MINUS" && n->child(0)->rhs.size() == 1 && n->child(2)->rhs.size() == 1) {
    const Node *t0 = n->child(0)->child(0), *t2 = n->child(2)->child(0);
    if (t0->rhs.size() == 1 && t0->rhs[0] == "ID" && t2->rhs.size() == 1 && t2->rhs[0] == "ID" &&
        t0->child(0)->lexeme == t2->child(0)->lexeme) {
      emitZeroReg(t);
      return;
    }
  }
  string tL = typeOf(n->child(0));
  string tR = typeOf(n->child(2));
  if (op == "PLUS") {
    if (tL == kTypeLongPtr && isConst(n->child(2), v)) { emitPtrAddConst(n->child(0), v, t, nf); return; }
    if (tR == kTypeLongPtr && isConst(n->child(0), v)) { emitPtrAddConst(n->child(2), v, t, nf); return; }
  } else if (op == "MINUS") {
    if (tL == kTypeLongPtr && isConst(n->child(2), v)) { emitPtrSubConst(n->child(0), v, t, nf); return; }
  }
  emitGenericAddSub(n, op, tL, tR, t, nf);
}

void CodeGen::genLvalueAddress(const Node* n, int t) {
  const auto& r = n->rhs;
  if (r[0] == "ID") {
    emitLoadConst(kRegScratchA, symTab.at(n->child(0)->lexeme));
    emit(fmt("  add x", t, ", x29, x", kRegScratchA));
  } else if (r[0] == "LPAREN") {
    genLvalueAddress(n->child(1), t);
  } else if (r[0] == "STAR") {
    const Node* b;
    long o;
    if (isPtrOffset(n->child(1), b, o)) {
      genExpr(b, t, t + 1);
      if (o != 0) {
        emitLoadConst(kRegScratchA, std::abs(o));
        const char* mnem = (o > 0 ? "add" : "sub");
        emit(fmt("  ", mnem, " x", t, ", x", t, ", x", kRegScratchA));
      }
    } else {
      genFactor(n->child(1), t, t + 1);
    }
  }
}

void CodeGen::genLvalue(const Node* n, int t) {
  const auto& r = n->rhs;
  if (r[0] == "ID") {
    string id = n->child(0)->lexeme;
    auto rit = regTab.find(id);
    if (rit != regTab.end()) emitMovReg(rit->second, t);
    else emitStoreToFrame(t, symTab.at(id));
  } else if (r[0] == "LPAREN") {
    genLvalue(n->child(1), t);
  } else {
    const Node* b;
    long o = 0;
    emitStoreToFrame(t, assignRhsSaveOff());
    int baseReg = 1;
    if (isPtrOffset(n->child(1), b, o)) {
      genExpr(b, 1, 2);
    } else {
      genFactor(n->child(1), 1, 2);
      o = 0;
    }
    emitLoadFromFrame(0, assignRhsSaveOff());
    const char* st = (o >= kFrameOffsetImmMin && o <= kFrameOffsetImmMax) ? "stur" : "str";
    emit(fmt("  ", st, " x0, [x", baseReg, ", ", o, "]"));
  }
}

void CodeGen::genDcls(const Node* n) {
  vector<const Node*> ds;
  while (n && !isEmptySt(n)) {
    ds.push_back(n);
    n = n->child(0);
  }
  for (int j = static_cast<int>(ds.size()) - 1; j >= 0; --j) {
    const Node* d = ds[j]->child(1);
    string id = d->child(1)->lexeme;
    const Node* init = ds[j]->child(3);
    if (init->kind == "NULL") {
      emitLoadConst(2, 1);
    } else {
      long v = stol(init->lexeme);
      if (v == 0) emitZeroReg(2);
      else emitLoadConst(2, v);
    }
    auto rit = regTab.find(id);
    if (rit != regTab.end()) emitMovReg(rit->second, 2);
    else emitStoreToFrame(2, symTab.at(id));
  }
}

void CodeGen::genTest(const Node* n, const string& L) {
  genExpr(n->child(0), 0, 1);
  genExpr(n->child(2), 1, 2);
  emit("  cmp x0, x1");
  bool u = (typeOf(n->child(0)) == kTypeLongPtr || typeOf(n->child(2)) == kTypeLongPtr);
  const string& op = n->child(1)->kind;
  if (u) {
    if (op == "EQ") emit("  b.eq " + L);
    else if (op == "NE") emit("  b.ne " + L);
    else if (op == "LT") emit("  b.lo " + L);
    else if (op == "LE") emit("  b.ls " + L);
    else if (op == "GE") emit("  b.hs " + L);
    else if (op == "GT") emit("  b.hi " + L);
  } else {
    auto it = kTestBranch.find(op);
    if (it != kTestBranch.end()) emit(fmt("  b.", it->second, " ", L));
  }
}

void CodeGen::genInvertedTest(const Node* n, const string& L) {
  genExpr(n->child(0), 0, 1);
  genExpr(n->child(2), 1, 2);
  emit("  cmp x0, x1");
  bool u = (typeOf(n->child(0)) == kTypeLongPtr || typeOf(n->child(2)) == kTypeLongPtr);
  const string& op = n->child(1)->kind;
  string inv;
  if (op == "EQ") inv = "ne";
  else if (op == "NE") inv = "eq";
  else if (op == "LT") inv = u ? "hs" : "ge";
  else if (op == "LE") inv = u ? "hi" : "gt";
  else if (op == "GE") inv = u ? "lo" : "lt";
  else if (op == "GT") inv = u ? "ls" : "le";
  else inv = "eq";
  emit(fmt("  b.", inv, " ", L));
}

void CodeGen::genStatement(const Node* n) {
  const auto& r = n->rhs;
  const string& head = r[0];
  if (head == "lvalue") {
    genExpr(n->child(2));
    genLvalue(n->child(0));
  } else if (head == "IF") {
    int sid = nextStructureId();
    string endL = labelWithId("endif", sid);
    if (isEmptySt(n->child(9))) {
      genInvertedTest(n->child(2), endL);
      genStatements(n->child(5));
      emit(endL + ":");
    } else {
      string eL = labelWithId("else", sid);
      genInvertedTest(n->child(2), eL);
      genStatements(n->child(5));
      emit("  b " + endL);
      emit(eL + ":");
      genStatements(n->child(9));
      emit(endL + ":");
    }
  } else if (head == "WHILE") {
    int sid = nextStructureId();
    string bL = labelWithId("wb", sid);
    string cL = labelWithId("wc", sid);
    string eL = labelWithId("we", sid);
    emit("  b " + cL);
    emit(bL + ":");
    genStatements(n->child(5));
    emit(cL + ":");
    genTest(n->child(2), bL);
    emit(eL + ":");
  } else if (head == "PRINTLN") {
    genExpr(n->child(2));
    emitCall("print");
  } else if (head == "PUTCHAR") {
    genExpr(n->child(2));
    emitCall("putchar");
  } else if (head == "DELETE") {
    genExpr(n->child(3));
    string sk = freshLabel("dn");
    emitLoadConst(kRegScratchA, 1);
    emit(fmt("  cmp x0, x", kRegScratchA));
    emit("  b.eq " + sk);
    emitCall("delete");
    emit(sk + ":");
  }
}

void CodeGen::genStatements(const Node* n) {
  vector<const Node*> st;
  while (n && n->kind == "statements" && n->numChildren() == 2) {
    st.push_back(n->child(1));
    n = n->child(0);
  }
  for (int i = static_cast<int>(st.size()) - 1; i >= 0; --i) genStatement(st[i]);
}

bool CodeGen::isPtrOffset(const Node* n, const Node*& b, long& o) {
  if (!n || n->kind != "expr") return false;
  const auto& r = n->rhs;
  long v;
  if (r.size() != 3 || (r[1] != "PLUS" && r[1] != "MINUS")) return false;
  if (typeOf(n->child(0)) == kTypeLongPtr && isConst(n->child(2), v)) {
    b = n->child(0);
    o = (r[1] == "PLUS" ? v : -v) * kBytesPerLong;
  } else if (r[1] == "PLUS" && typeOf(n->child(2)) == kTypeLongPtr && isConst(n->child(0), v)) {
    b = n->child(2);
    o = v * kBytesPerLong;
  } else {
    return false;
  }
  return (o >= kFrameOffsetImmMin && o <= kFrameOffsetImmMax) ||
         (o >= 0 && o <= kPtrLargeOffsetMax && o % kBytesPerLong == 0);
}

// Walks the procedures subtree; appends each procedure/main node to out in emission order.
void collectProcedures(const Node* ps, vector<const Node*>& out) {
  vector<const Node*> nodes;
  while (ps && ps->kind == "procedures") {
    if (ps->numChildren() == 1) {
      nodes.push_back(ps->child(0));
      break;
    }
    nodes.push_back(ps->child(0));
    ps = ps->child(1);
  }
  for (int i = static_cast<int>(nodes.size()) - 1; i >= 0; --i) out.push_back(nodes[i]);
}

// Sets p/g/t/h when println, getchar, putchar, or heap (new/delete) are needed for imports.
void scanFeatureUses(const Node* root, bool& p, bool& g, bool& t, bool& h) {
  vector<const Node*> st = {root};
  while (!st.empty()) {
    const Node* n = st.back();
    st.pop_back();
    if (!n) continue;
    if (n->kind == "PRINTLN") p = true;
    else if (n->kind == "GETCHAR") g = true;
    else if (n->kind == "PUTCHAR") t = true;
    else if (n->kind == "factor" && !n->rhs.empty() && n->rhs[0] == "NEW") h = true;
    else if (n->kind == "statement" && !n->rhs.empty() && n->rhs[0] == "DELETE") h = true;
    for (int i = static_cast<int>(n->numChildren()) - 1; i >= 0; --i) st.push_back(n->child(i));
  }
}

// Clears and fills cg.symTab, varType, regTab for one procedure (wain if w, else user procedure).
void buildSymbolTable(CodeGen& cg, const Node* p, bool w) {
  cg.symTab.clear();
  cg.varType.clear();
  cg.regTab.clear();
  unordered_map<string, int> use;
  set<string> addr;
  vector<const Node*> st = {p};
  while (!st.empty()) {
    const Node* n = st.back();
    st.pop_back();
    if (!n) continue;
    if (n->kind == "ID") use[n->lexeme]++;
    const auto& r = n->rhs;
    if (n->kind == "factor" && r.size() == 2 && r[0] == "AMP") {
      const Node* lv = n->child(1);
      while (lv && lv->numChildren() == 3) lv = lv->child(1);
      if (lv && lv->kind == "lvalue" && lv->rhs[0] == "ID") addr.insert(lv->child(0)->lexeme);
    }
    for (int i = static_cast<int>(n->numChildren()) - 1; i >= 0; --i) st.push_back(n->child(i));
  }
  vector<string> loc;
  if (w) {
    string id0 = p->child(3)->child(1)->lexeme;
    string id1 = p->child(5)->child(1)->lexeme;
    cg.symTab[id0] = 0;
    cg.symTab[id1] = kBytesPerLong;
    cg.varType[id0] = typeFromDcl(p->child(3));
    cg.varType[id1] = typeFromDcl(p->child(5));
  } else {
    const Node* ps = p->child(3);
    if (ps->numChildren() > 0) {
      const Node* cur = ps->child(0);
      int i = 0;
      for (;;) {
        string id = cur->child(0)->child(1)->lexeme;
        cg.symTab[id] = kBytesPerLong * i;
        cg.varType[id] = typeFromDcl(cur->child(0));
        if (cur->numChildren() == 3) { cur = cur->child(2); ++i; }
        else break;
      }
    }
  }
  const Node* dclsCur = p->child(w ? 8 : 6);
  vector<const Node*> dNodes;
  while (dclsCur && dclsCur->numChildren() >= 2) {
    dNodes.push_back(dclsCur->child(1));
    dclsCur = dclsCur->child(0);
  }
  for (int j = static_cast<int>(dNodes.size()) - 1; j >= 0; --j) {
    string id = dNodes[j]->child(1)->lexeme;
    loc.push_back(id);
    cg.symTab[id] = -kBytesPerLong * static_cast<int>(loc.size());
    cg.varType[id] = typeFromDcl(dNodes[j]);
  }
  vector<string> cand;
  for (const auto& id : loc) {
    if (!addr.count(id)) cand.push_back(id);
  }
  stable_sort(cand.begin(), cand.end(), [&](const string& a, const string& b) {
    if (use[a] != use[b]) return use[a] > use[b];
    return a < b;
  });
  for (int i = 0; i < min(static_cast<int>(cand.size()), kMaxPromotedVars); ++i) {
    cg.regTab[cand[i]] = kCalleeSavedBase + i;
  }
}

// --- Size optimizations ---
// Returns true iff the subtree contains no externally-observable / call-site
// effect (no user-proc call, no I/O, no heap op). Used to gate frame elision.
bool isPureBody(const Node* root) {
  vector<const Node*> st = {root};
  while (!st.empty()) {
    const Node* n = st.back();
    st.pop_back();
    if (!n) continue;
    if (n->kind == "factor" && !n->rhs.empty()) {
      const string& h = n->rhs[0];
      if (h == "GETCHAR" || h == "NEW") return false;
      if (h == "ID" && n->rhs.size() >= 2 && n->rhs[1] == "LPAREN") return false;
    }
    if (n->kind == "statement" && !n->rhs.empty()) {
      const string& h = n->rhs[0];
      if (h == "PRINTLN" || h == "PUTCHAR" || h == "DELETE") return false;
    }
    for (size_t i = 0; i < n->numChildren(); ++i) st.push_back(n->child(i));
  }
  return true;
}

// Trivial leaf procedure: no params, no locals, empty statements, pure body.
// The whole frame setup / teardown is dead weight — we can emit just
// "<eval return>; br x30" and drop the prologue + epilogue entirely.
// (wain is excluded — caller is the loader, frame layout assumptions differ.)
bool isTrivialLeafProc(const Node* p) {
  if (p->child(3)->numChildren() > 0) return false;  // has params
  if (!isEmptySt(p->child(6))) return false;          // has locals
  if (!isEmptySt(p->child(7))) return false;          // has body stmts
  return isPureBody(p);
}

// True iff `retExpr` is exactly  expr -> term -> factor -> ID LPAREN [args] RPAREN
// with arg count <= kArgRegCount (so all args fit in x0..x7, no stack passing).
// In that shape the call can be turned into a tail jump: evaluate args, run
// epilogue (restoring caller's x30), then  ldr x8,=Pf ; br x8.  Saves one
// instruction (the standalone "br x30") per eligible return site, and keeps
// any further reduction in the literal pool dedup (Pf symbol unique anyway).
bool detectTailCall(const Node* retExpr, string& outName,
                    vector<const Node*>& outArgs) {
  if (!retExpr || retExpr->kind != "expr" || retExpr->rhs.size() != 1) return false;
  const Node* t = retExpr->child(0);
  if (t->kind != "term" || t->rhs.size() != 1) return false;
  const Node* f = t->child(0);
  if (!f || f->kind != "factor" || f->rhs.size() < 3) return false;
  if (f->rhs[0] != "ID" || f->rhs[1] != "LPAREN") return false;
  outName = f->child(0)->lexeme;
  outArgs.clear();
  if (f->rhs.size() == 4) {
    const Node* cur = f->child(2);
    for (;;) {
      outArgs.push_back(cur->child(0));
      if (cur->numChildren() == 3) cur = cur->child(2);
      else break;
    }
  }
  return outArgs.size() <= static_cast<size_t>(kArgRegCount);
}

// Emits one procedure body (literal pool, prologue, statements, epilogue) to stdout.
void emitProcedure(CodeGen& cg, const Node* p, bool w, bool heapImports) {
  cg.beginLiteralPool();

  // Trivial-leaf fast path: emit only the return-expr eval and br x30.
  if (!w && isTrivialLeafProc(p)) {
    cg.genExpr(p->child(9));
    cg.emit("  br x30");
    cg.endLiteralPool();
    cout << cg.flushBuffer();
    return;
  }

  const Node *dcls = p->child(w ? 8 : 6);
  const Node *stmts = p->child(w ? 9 : 7);
  const Node *ret = p->child(w ? 11 : 9);
  int nL = 0;
  const Node* dclsTmp = dcls;
  while (dclsTmp && dclsTmp->numChildren() >= 2) {
    ++nL;
    dclsTmp = dclsTmp->child(0);
  }
  int nP = w ? kWainParams : 0;
  if (!w && p->child(3)->numChildren() > 0) {
    const Node* curr = p->child(3)->child(0);
    nP = 1;
    while (curr->numChildren() == 3) {
      curr = curr->child(2);
      ++nP;
    }
  }
  cg.emitPrologue(nP, nL, w);
  for (auto& kv : cg.regTab) cg.emitLoadFromFrame(kv.second, cg.symTab[kv.first]);
  if (w && heapImports) {
    // init expects (x0=arrayPtr, x1=arrayLen) when wain(long*, long); otherwise (0,0).
    if (cg.varType[p->child(3)->child(1)->lexeme] == kTypeLongPtr) {
      cg.emit("  ldur x0, [x29, 0]");
      cg.emit("  ldur x1, [x29, 8]");
    } else {
      cg.emitZeroReg(0);
      cg.emitZeroReg(1);
    }
    cg.emitCall("init");
  }
  cg.genDcls(dcls);
  cg.genStatements(stmts);

  // Tail-call optimization: "return f(args);" -> evaluate args, run frame
  // teardown, then  ldr x8,=Pf ; br x8.  x30 has been restored to *our*
  // caller, so Pf returns directly to our caller (skipping a redundant
  // "blr Pf; br x30" hop).
  string tailName;
  vector<const Node*> tailArgs;
  if (detectTailCall(ret, tailName, tailArgs)) {
    for (size_t i = 0; i < tailArgs.size(); ++i) {
      cg.genExpr(tailArgs[i], static_cast<int>(i), static_cast<int>(i) + 1);
    }
    cg.emitEpilogueWithoutReturn();
    cg.emitLoadSymbolAddr(8, mangleUserProc(tailName));
    cg.emit("  br x8");
  } else {
    cg.genExpr(ret);
    cg.emitEpilogue();
  }
  cg.endLiteralPool();
  cout << cg.flushBuffer();
}

}  // namespace

int main() {
  Parser par;
  unique_ptr<Node> root = par.parseOne();
  if (!root) {
    cerr << "ERROR gen: could not parse .wlp4ti input\n";
    return 1;
  }
  const Node* ps = (root->kind == "start") ? root->child(1) : root.get();
  vector<const Node*> pl;
  collectProcedures(ps, pl);
  bool needPrint = false, needGetchar = false, needPutchar = false, needHeap = false;
  for (const Node* n : pl) scanFeatureUses(n, needPrint, needGetchar, needPutchar, needHeap);
  if (needHeap) cout << ".import init\n.import new\n.import delete\n";
  if (needPrint) cout << ".import print\n";
  CodeGen cg;
  for (const Node* n : pl) {
    if (n->kind == "main") {
      cout << mangleUserProc("wain") << ":\n";
      buildSymbolTable(cg, n, /*w=*/true);
      emitProcedure(cg, n, /*w=*/true, needHeap);
    } else {
      string nm = mangleUserProc(n->child(1)->lexeme);
      cout << nm << ":\n";
      buildSymbolTable(cg, n, /*w=*/false);
      emitProcedure(cg, n, /*w=*/false, /*heapImports=*/false);
    }
  }
  if (needGetchar) {
    cout << "getchar:\n";
    cg.beginLiteralPool();
    cg.emitGetcharStub();
    cg.endLiteralPool();
    cout << cg.flushBuffer();
  }
  if (needPutchar) {
    cout << "putchar:\n";
    cg.beginLiteralPool();
    cg.emitPutcharStub();
    cg.endLiteralPool();
    cout << cg.flushBuffer();
  }
  return 0;
}
