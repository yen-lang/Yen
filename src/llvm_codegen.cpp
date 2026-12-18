// ============================================================================
// YEN native code generator (yenc backend)
//
// Lowers the YEN AST to LLVM IR with static types. See llvm_codegen.h for the
// language model. The generator works in three steps:
//
//   1. collect(): registers declarations (functions, structs, impls, enums,
//      externs, imports) and gathers executable top-level statements.
//   2. Top-level variables become module globals so functions can read them;
//      their types are inferred up front.
//   3. Statements are emitted into an implicit `main`. Functions are emitted
//      on demand per distinct argument-type tuple (monomorphization).
//
// Types are inferred by a side-effect-free pass (infer*) that mirrors the
// emission rules; emission (emit*) produces typed values (TV).
// ============================================================================

#include "yen/llvm_codegen.h"

#ifdef HAVE_LLVM

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <unordered_map>

#include <llvm/ADT/StringMap.h>
#include <llvm/Analysis/CGSCCPassManager.h>
#include <llvm/Analysis/LoopAnalysisManager.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/PassManager.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Target/TargetOptions.h>
#include <llvm/TargetParser/Host.h>

#include "yen/lexer.h"
#include "yen/parser.h"
#include "../src/yen_runtime.h"

namespace yen {

// ============================================================================
// TYPES
// ============================================================================

struct Ty {
    enum K { Unknown, Void, Bool, Int, Float, Str, Struct, Array, Enum };
    K k = Unknown;
    int bits = 64;
    bool sign = true;
    std::string name;            // Struct / Enum name
    std::shared_ptr<Ty> elem;    // Array element

    static Ty unknown() { return Ty(); }
    static Ty voidT() { Ty t; t.k = Void; return t; }
    static Ty boolT() { Ty t; t.k = Bool; return t; }
    static Ty intT(int bits = 64, bool sign = true) { Ty t; t.k = Int; t.bits = bits; t.sign = sign; return t; }
    static Ty floatT(int bits = 64) { Ty t; t.k = Float; t.bits = bits; return t; }
    static Ty strT() { Ty t; t.k = Str; return t; }
    static Ty structT(const std::string& n) { Ty t; t.k = Struct; t.name = n; return t; }
    static Ty enumT(const std::string& n) { Ty t; t.k = Enum; t.name = n; return t; }
    static Ty arrayT(const Ty& e) { Ty t; t.k = Array; t.elem = std::make_shared<Ty>(e); return t; }

    bool known() const { return k != Unknown && (k != Array || (elem && elem->known())); }
    bool isInt() const { return k == Int; }
    bool isFloat() const { return k == Float; }
    bool isNum() const { return k == Int || k == Float; }

    bool operator==(const Ty& o) const {
        if (k != o.k) return false;
        switch (k) {
            case Int: return bits == o.bits && sign == o.sign;
            case Float: return bits == o.bits;
            case Struct: case Enum: return name == o.name;
            case Array: return elem && o.elem && *elem == *o.elem;
            default: return true;
        }
    }
    bool operator!=(const Ty& o) const { return !(*this == o); }

    std::string str() const {
        switch (k) {
            case Unknown: return "{unknown}";
            case Void: return "void";
            case Bool: return "bool";
            case Int:
                if (bits == 64 && sign) return "int";
                return std::string(sign ? "i" : "u") + std::to_string(bits);
            case Float: return bits == 64 ? "float" : "f32";
            case Str: return "string";
            case Struct: case Enum: return name;
            case Array: return "[" + (elem ? elem->str() : std::string("?")) + "]";
        }
        return "?";
    }
};

struct TV {
    llvm::Value* v = nullptr;
    Ty t;
    TV() = default;
    TV(llvm::Value* v, Ty t) : v(v), t(std::move(t)) {}
};

struct CompileError : std::runtime_error {
    int line;
    CompileError(const std::string& m, int l) : std::runtime_error(m), line(l) {}
};

// ============================================================================
// IMPLEMENTATION STATE
// ============================================================================

class CodeGenImpl {
public:
    // ---- LLVM objects
    std::unique_ptr<llvm::LLVMContext> ctx;
    std::unique_ptr<llvm::Module> mod;
    std::unique_ptr<llvm::IRBuilder<>> b;
    std::unique_ptr<llvm::TargetMachine> tm;
    llvm::StructType* arrayHdrTy = nullptr;  // { ptr data, i64 len, i64 cap }

    // ---- options
    std::string sourceFile;
    std::string sourceDir = ".";
    bool debugInfo = false;
    bool nativeCPU = false;
    std::vector<std::string> linkFlags;
    int curLine = 0;

    // ---- declarations
    struct StructInfo {
        const StructStmt* decl = nullptr;
        std::vector<std::string> fields;
        std::vector<Ty> types;
        llvm::StructType* llty = nullptr;
        std::map<std::string, const FunctionStmt*> methods;
        bool resolved = false;
        int fieldIndex(const std::string& f) const {
            for (size_t i = 0; i < fields.size(); ++i) if (fields[i] == f) return (int)i;
            return -1;
        }
    };
    struct EnumInfo {
        std::vector<std::string> variants;
        llvm::GlobalVariable* names = nullptr;  // [N x ptr] variant names for printing
    };
    struct ExternFn { llvm::Function* fn; std::vector<Ty> params; Ty ret; bool vararg; };
    struct FnInstance { llvm::Function* fn; std::vector<Ty> params; Ty ret; bool hasThis; };

    std::map<std::string, const FunctionStmt*> functions;
    std::set<const FunctionStmt*> exported;
    std::map<std::string, StructInfo> structs;
    std::map<std::string, EnumInfo> enums;
    std::map<std::string, const TraitStmt*> traits;
    std::map<std::string, ExternFn> externs;
    std::map<std::string, FnInstance> instances;
    std::map<std::string, Ty> retCache;
    std::set<std::string> inferring;

    struct GlobalVar { llvm::GlobalVariable* gv; Ty t; bool mut; };
    std::map<std::string, GlobalVar> globals;
    std::map<std::string, Ty> globalTypes;  // inference view of globals

    std::vector<std::vector<std::unique_ptr<Statement>>> importedAsts;
    std::set<std::string> importedFiles;
    std::vector<const Statement*> mainStmts;
    std::map<const InterpolatedStringExpr*, std::vector<std::pair<std::string, std::unique_ptr<Expression>>>> interpCache;

    // ---- per-function emission context
    struct Var { llvm::Value* ptr; Ty t; bool mut; };
    struct Scope {
        std::unordered_map<std::string, Var> vars;
        std::vector<const Statement*> defers;
    };
    struct LoopCtx { llvm::BasicBlock* brk; llvm::BasicBlock* cont; size_t depth; };
    struct FnCtx {
        llvm::Function* fn = nullptr;
        Ty ret;
        std::vector<Scope> scopes;
        std::vector<LoopCtx> loops;
        std::string structName;
        llvm::Value* thisPtr = nullptr;
        bool isMain = false;
        std::string displayName;
    };
    FnCtx* cur = nullptr;

    // ---- inference environment
    struct Env {
        std::vector<std::unordered_map<std::string, Ty>> scopes;
        std::string structName;
        std::vector<Ty> returns;
        bool hasThis = false;
    };

    // ======================================================================
    CodeGenImpl(const std::string& moduleName) {
        llvm::InitializeNativeTarget();
        llvm::InitializeNativeTargetAsmPrinter();
        llvm::InitializeNativeTargetAsmParser();
        ctx = std::make_unique<llvm::LLVMContext>();
        mod = std::make_unique<llvm::Module>(moduleName, *ctx);
        b = std::make_unique<llvm::IRBuilder<>>(*ctx);
        arrayHdrTy = llvm::StructType::create(*ctx, {ptrTy(), i64(), i64()}, "YenArray");
        createTargetMachine();
    }

    void createTargetMachine() {
        std::string triple = llvm::sys::getProcessTriple();
        mod->setTargetTriple(triple);
        std::string err;
        const llvm::Target* target = llvm::TargetRegistry::lookupTarget(triple, err);
        if (!target) {
            std::cerr << "yenc: cannot find target " << triple << ": " << err << "\n";
            return;
        }
        std::string cpu = "generic";
        std::string features;
        if (nativeCPU) {
            cpu = llvm::sys::getHostCPUName().str();
            llvm::StringMap<bool> feats;
            if (llvm::sys::getHostCPUFeatures(feats)) {
                for (auto& f : feats) {
                    if (!features.empty()) features += ",";
                    features += (f.second ? "+" : "-") + f.first().str();
                }
            }
        }
        llvm::TargetOptions opt;
        tm.reset(target->createTargetMachine(triple, cpu, features, opt, llvm::Reloc::PIC_,
                                             std::nullopt, llvm::CodeGenOpt::Aggressive));
        if (tm) mod->setDataLayout(tm->createDataLayout());
    }

    // ======================================================================
    // Small helpers
    // ======================================================================
    llvm::Type* ptrTy() { return llvm::PointerType::getUnqual(*ctx); }
    llvm::IntegerType* i64() { return llvm::Type::getInt64Ty(*ctx); }
    llvm::IntegerType* i32() { return llvm::Type::getInt32Ty(*ctx); }
    llvm::IntegerType* i8() { return llvm::Type::getInt8Ty(*ctx); }
    llvm::IntegerType* i1() { return llvm::Type::getInt1Ty(*ctx); }
    llvm::Type* f64() { return llvm::Type::getDoubleTy(*ctx); }
    llvm::Constant* ci64(int64_t v) { return llvm::ConstantInt::get(i64(), v, true); }

    [[noreturn]] void fail(const std::string& msg) { throw CompileError(msg, curLine); }

    llvm::Type* llType(const Ty& t) {
        switch (t.k) {
            case Ty::Void: return llvm::Type::getVoidTy(*ctx);
            case Ty::Bool: return i1();
            case Ty::Int: return llvm::IntegerType::get(*ctx, t.bits);
            case Ty::Float: return t.bits == 32 ? llvm::Type::getFloatTy(*ctx) : f64();
            case Ty::Str: return ptrTy();
            case Ty::Array: return ptrTy();
            case Ty::Enum: return i64();
            case Ty::Struct: {
                auto& si = structInfo(t.name);
                return si.llty;
            }
            case Ty::Unknown: break;
        }
        fail("internal: cannot lower unknown type");
    }

    uint64_t sizeOf(const Ty& t) { return mod->getDataLayout().getTypeAllocSize(llType(t)); }

    StructInfo& structInfo(const std::string& name) {
        auto it = structs.find(name);
        if (it == structs.end()) fail("unknown struct `" + name + "`");
        return it->second;
    }

    Ty parseType(const std::string& s) {
        if (s.size() >= 2 && s.front() == '[' && s.back() == ']')
            return Ty::arrayT(parseType(s.substr(1, s.size() - 2)));
        static const std::map<std::string, Ty> prims = {
            {"int", Ty::intT(64)}, {"i64", Ty::intT(64)}, {"int64", Ty::intT(64)}, {"isize", Ty::intT(64)},
            {"i32", Ty::intT(32)}, {"int32", Ty::intT(32)},
            {"i16", Ty::intT(16)}, {"int16", Ty::intT(16)},
            {"i8", Ty::intT(8)}, {"int8", Ty::intT(8)},
            {"uint", Ty::intT(64, false)}, {"u64", Ty::intT(64, false)}, {"uint64", Ty::intT(64, false)},
            {"usize", Ty::intT(64, false)},
            {"u32", Ty::intT(32, false)}, {"uint32", Ty::intT(32, false)},
            {"u16", Ty::intT(16, false)}, {"uint16", Ty::intT(16, false)},
            {"u8", Ty::intT(8, false)}, {"uint8", Ty::intT(8, false)}, {"byte", Ty::intT(8, false)},
            {"float", Ty::floatT(64)}, {"f64", Ty::floatT(64)}, {"float64", Ty::floatT(64)}, {"double", Ty::floatT(64)},
            {"f32", Ty::floatT(32)}, {"float32", Ty::floatT(32)},
            {"bool", Ty::boolT()}, {"string", Ty::strT()}, {"str", Ty::strT()}, {"void", Ty::voidT()},
        };
        auto it = prims.find(s);
        if (it != prims.end()) return it->second;
        if (structs.count(s)) return Ty::structT(s);
        if (enums.count(s)) return Ty::enumT(s);
        fail("unknown type `" + s + "`");
    }

    llvm::AllocaInst* entryAlloca(llvm::Type* ty, const std::string& name) {
        llvm::BasicBlock& entry = cur->fn->getEntryBlock();
        llvm::IRBuilder<> tmp(&entry, entry.begin());
        return tmp.CreateAlloca(ty, nullptr, name);
    }

    bool terminated() { return b->GetInsertBlock()->getTerminator() != nullptr; }

    // After return/break/continue, later statements go into an unreachable block.
    void startDeadBlock() {
        auto* bb = llvm::BasicBlock::Create(*ctx, "dead", cur->fn);
        b->SetInsertPoint(bb);
    }

    llvm::Value* strConst(const std::string& s) {
        return b->CreateGlobalStringPtr(s, ".str");
    }

    llvm::Function* rt(const std::string& name, llvm::Type* ret, std::vector<llvm::Type*> params,
                       bool vararg = false) {
        if (auto* f = mod->getFunction(name)) return f;
        auto* ft = llvm::FunctionType::get(ret, params, vararg);
        return llvm::Function::Create(ft, llvm::Function::ExternalLinkage, name, mod.get());
    }

    llvm::Value* call(const std::string& name, llvm::Type* ret, std::vector<llvm::Type*> params,
                      std::vector<llvm::Value*> args) {
        return b->CreateCall(rt(name, ret, params), args);
    }

    llvm::Value* lineConst() { return ci64(curLine); }

    void emitPanic(llvm::Value* msg) {
        auto* f = rt("yen_panic", llvm::Type::getVoidTy(*ctx), {ptrTy(), i64()});
        f->setDoesNotReturn();
        b->CreateCall(f, {msg, lineConst()});
        b->CreateUnreachable();
    }

    // Branch to a panic block when `cond` is true.
    void panicIf(llvm::Value* cond, const std::string& msg) {
        auto* bad = llvm::BasicBlock::Create(*ctx, "panic", cur->fn);
        auto* ok = llvm::BasicBlock::Create(*ctx, "ok", cur->fn);
        b->CreateCondBr(cond, bad, ok, llvm::MDBuilder(*ctx).createBranchWeights(1, 1 << 20));
        b->SetInsertPoint(bad);
        emitPanic(strConst(msg));
        b->SetInsertPoint(ok);
    }

    llvm::Value* toI8(llvm::Value* boolV) { return b->CreateZExt(boolV, i8()); }
    llvm::Value* fromI8(llvm::Value* v) { return b->CreateICmpNE(v, llvm::ConstantInt::get(i8(), 0)); }

    // ======================================================================
    // Scopes & variables
    // ======================================================================
    void pushScope() { cur->scopes.emplace_back(); }

    void emitDefers(const Scope& s) {
        for (auto it = s.defers.rbegin(); it != s.defers.rend(); ++it) {
            if (terminated()) break;
            emitStmt(*it);
        }
    }

    void popScope() {
        Scope pending;
        pending.defers = std::move(cur->scopes.back().defers);
        cur->scopes.back().defers.clear();
        if (!terminated()) emitDefers(pending);
        cur->scopes.pop_back();
    }

    // Run defers of every scope deeper than `depth` (for return/break/continue).
    void emitDefersDownTo(size_t depth) {
        for (size_t i = cur->scopes.size(); i > depth; --i) {
            Scope copy;
            copy.defers = cur->scopes[i - 1].defers;
            emitDefers(copy);
        }
    }

    Var* lookupLocal(const std::string& name) {
        if (!cur) return nullptr;
        for (auto it = cur->scopes.rbegin(); it != cur->scopes.rend(); ++it) {
            auto f = it->vars.find(name);
            if (f != it->vars.end()) return &f->second;
        }
        return nullptr;
    }

    struct VarRef { llvm::Value* ptr; Ty t; bool mut; };

    bool lookupVar(const std::string& name, VarRef& out) {
        if (Var* v = lookupLocal(name)) { out = {v->ptr, v->t, v->mut}; return true; }
        auto g = globals.find(name);
        if (g != globals.end()) { out = {g->second.gv, g->second.t, g->second.mut}; return true; }
        return false;
    }

    void defineLocal(const std::string& name, const TV& val, bool mut) {
        if (val.t.k == Ty::Void) fail("cannot bind `" + name + "` to a value of type void");
        llvm::AllocaInst* a = entryAlloca(llType(val.t), name);
        b->CreateStore(val.v, a);
        cur->scopes.back().vars[name] = Var{a, val.t, mut};
    }

    // ======================================================================
    // DECLARATION COLLECTION
    // ======================================================================
    void collect(const std::vector<std::unique_ptr<Statement>>& stmts, bool topFile) {
        for (const auto& s : stmts) collectOne(s.get(), topFile);
    }

    void collectOne(const Statement* s, bool topFile) {
        curLine = s->location.line;
        if (auto* e = dynamic_cast<const ExportStmt*>(s)) {
            if (auto* f = dynamic_cast<const FunctionStmt*>(e->statement.get())) exported.insert(f);
            collectOne(e->statement.get(), topFile);
        } else if (auto* f = dynamic_cast<const FunctionStmt*>(s)) {
            if (functions.count(f->name)) fail("function `" + f->name + "` is defined more than once");
            functions[f->name] = f;
        } else if (auto* st = dynamic_cast<const StructStmt*>(s)) {
            if (structs.count(st->name)) fail("struct `" + st->name + "` is defined more than once");
            StructInfo si;
            si.decl = st;
            si.fields = st->fields;
            for (auto* m : st->methods) si.methods[m->name] = m;
            si.llty = llvm::StructType::create(*ctx, "struct." + st->name);
            structs[st->name] = std::move(si);
        } else if (auto* im = dynamic_cast<const ImplStmt*>(s)) {
            pendingImpls.push_back(im);
        } else if (auto* tr = dynamic_cast<const TraitStmt*>(s)) {
            traits[tr->name] = tr;
        } else if (auto* en = dynamic_cast<const EnumStmt*>(s)) {
            for (const auto& p : en->variantParams)
                if (!p.empty()) fail("enum variants with data are not supported by yenc yet (`" + en->name + "`)");
            EnumInfo ei;
            ei.variants = en->values;
            enums[en->name] = ei;
        } else if (auto* ex = dynamic_cast<const ExternBlock*>(s)) {
            pendingExterns.push_back(ex);
        } else if (auto* imp = dynamic_cast<const ImportStmt*>(s)) {
            collectImport(imp->path);
        } else if (dynamic_cast<const ClassStmt*>(s)) {
            fail("classes are not supported by yenc yet; use `struct` with methods "
                 "(struct Name { field: type; func method() { ... } })");
        } else {
            if (topFile) mainStmts.push_back(s);
        }
    }

    std::vector<const ImplStmt*> pendingImpls;
    std::vector<const ExternBlock*> pendingExterns;

    void collectImport(const std::string& path) {
        std::vector<std::string> candidates = {sourceDir + "/" + path, path};
        if (path.find(".yen") == std::string::npos) {
            candidates.push_back(sourceDir + "/" + path + ".yen");
            candidates.push_back(path + ".yen");
        }
        for (const auto& c : candidates) {
            std::ifstream in(c);
            if (!in) continue;
            if (importedFiles.count(c)) return;
            importedFiles.insert(c);
            std::stringstream ss;
            ss << in.rdbuf();
            Lexer lx(ss.str());
            auto toks = lx.tokenize();
            Parser p(toks);
            auto ast = p.parse();
            if (p.hadError()) fail("failed to parse imported module `" + path + "`");
            importedAsts.push_back(std::move(ast));
            int saved = curLine;
            // Imported modules contribute declarations only.
            collect(importedAsts.back(), false);
            curLine = saved;
            return;
        }
        fail("cannot find module `" + path + "`");
    }

    void resolveDeclarations() {
        // Struct field types (may reference other structs).
        for (auto& [name, si] : structs) {
            curLine = si.decl->location.line;
            for (size_t i = 0; i < si.fields.size(); ++i) {
                const std::string& ft = i < si.decl->fieldTypes.size() ? si.decl->fieldTypes[i] : "";
                if (ft.empty())
                    fail("struct `" + name + "`: field `" + si.fields[i] +
                         "` needs a type for native compilation (e.g. `" + si.fields[i] + ": int;`)");
                si.types.push_back(parseType(ft));
            }
        }
        // Detect by-value recursion, then set bodies in dependency order.
        std::set<std::string> visiting;
        std::function<void(const std::string&)> resolve = [&](const std::string& n) {
            auto& si = structs[n];
            if (si.resolved) return;
            if (visiting.count(n)) fail("struct `" + n + "` contains itself by value; use an array field instead");
            visiting.insert(n);
            std::vector<llvm::Type*> body;
            for (auto& t : si.types) {
                if (t.k == Ty::Struct) resolve(t.name);
                body.push_back(llType(t));
            }
            si.llty->setBody(body);
            si.resolved = true;
            visiting.erase(n);
        };
        for (auto& [name, si] : structs) resolve(name);

        // impl blocks: attach methods (and trait defaults) to structs.
        for (auto* im : pendingImpls) {
            curLine = im->location.line;
            auto it = structs.find(im->className);
            if (it == structs.end()) fail("impl for unknown struct `" + im->className + "`");
            for (const auto& m : im->methods) {
                if (it->second.methods.count(m->name))
                    fail("method `" + im->className + "." + m->name + "` is defined more than once");
                it->second.methods[m->name] = m.get();
            }
            if (!im->traitName.empty()) {
                auto tr = traits.find(im->traitName);
                if (tr == traits.end()) fail("unknown trait `" + im->traitName + "`");
                for (const auto& d : tr->second->defaultMethods)
                    if (!it->second.methods.count(d->name)) it->second.methods[d->name] = d.get();
                for (const auto& req : tr->second->requiredMethods)
                    if (!it->second.methods.count(req))
                        fail("struct `" + im->className + "` does not implement `" + req +
                             "` required by trait `" + im->traitName + "`");
            }
        }

        // Enum name tables for printing.
        for (auto& [name, ei] : enums) {
            std::vector<llvm::Constant*> names;
            for (auto& v : ei.variants) {
                auto* gs = b->CreateGlobalString(name + "." + v, ".enum." + name, 0, mod.get());
                names.push_back(gs);
            }
            auto* at = llvm::ArrayType::get(ptrTy(), names.size());
            ei.names = new llvm::GlobalVariable(*mod, at, true, llvm::GlobalValue::PrivateLinkage,
                                                llvm::ConstantArray::get(at, names), "enum." + name);
        }

        // extern "C" blocks.
        for (auto* ex : pendingExterns) {
            curLine = ex->location.line;
            for (const auto& d : ex->functions) {
                ExternFn ef;
                std::vector<llvm::Type*> ps;
                for (const auto& pt : d->parameterTypes) {
                    Ty t = externType(pt);
                    ef.params.push_back(t);
                    ps.push_back(llType(t));
                }
                ef.ret = externType(d->returnType);
                ef.vararg = d->isVarArg;
                auto* ft = llvm::FunctionType::get(llType(ef.ret), ps, d->isVarArg);
                auto callee = mod->getOrInsertFunction(d->name, ft);
                ef.fn = llvm::dyn_cast<llvm::Function>(callee.getCallee());
                if (!ef.fn) fail("extern `" + d->name + "` conflicts with an existing declaration");
                externs[d->name] = ef;
            }
        }
    }

    Ty externType(const std::string& s) {
        if (s.empty() || s == "void") return Ty::voidT();
        if (s[0] == '*') return Ty::strT();  // raw pointers travel as opaque `ptr`
        if (s == "char") return Ty::intT(8);
        if (s == "FILE") return Ty::strT();
        if (s == "int") return Ty::intT(32);   // C int
        if (s == "float") return Ty::floatT(32);  // C float
        return parseType(s);
    }

    // ======================================================================
    // TYPE INFERENCE (no code emitted)
    // ======================================================================
    static bool isIntLiteral(const Expression* e) {
        if (auto* n = dynamic_cast<const NumberExpr*>(e)) return n->isInteger;
        if (auto* l = dynamic_cast<const LiteralExpr*>(e)) return l->value.holds_alternative<int>();
        if (auto* u = dynamic_cast<const UnaryExpr*>(e)) return u->op == UnaryOp::Neg && isIntLiteral(u->right.get());
        return false;
    }
    static bool isFloatLiteral(const Expression* e) {
        if (auto* n = dynamic_cast<const NumberExpr*>(e)) return !n->isInteger;
        if (auto* l = dynamic_cast<const LiteralExpr*>(e)) return l->value.holds_alternative<double>();
        if (auto* u = dynamic_cast<const UnaryExpr*>(e)) return u->op == UnaryOp::Neg && isFloatLiteral(u->right.get());
        return false;
    }

    Ty lookupEnv(Env& env, const std::string& name) {
        for (auto it = env.scopes.rbegin(); it != env.scopes.rend(); ++it) {
            auto f = it->find(name);
            if (f != it->end()) return f->second;
        }
        auto g = globalTypes.find(name);
        if (g != globalTypes.end()) return g->second;
        return Ty::unknown();
    }

    // Numeric unification shared by inference and emission.
    Ty unifyNumeric(const Ty& a, const Ty& b, bool aLit, bool bLit, bool strict) {
        if (!a.known() || !b.known()) return Ty::unknown();
        if (a == b) return a;
        if (a.isFloat() && b.isFloat()) return Ty::floatT(std::max(a.bits, b.bits));
        if (a.isFloat() && b.isInt()) return a;
        if (b.isFloat() && a.isInt()) return b;
        if (a.isInt() && b.isInt()) {
            if (aLit) return b;
            if (bLit) return a;
            if (a.sign == b.sign) return Ty::intT(std::max(a.bits, b.bits), a.sign);
            // Mixed signedness: widen to a signed type that holds both, if any.
            const Ty& s = a.sign ? a : b;
            const Ty& u = a.sign ? b : a;
            if (s.bits > u.bits) return s;
            if (strict) fail("cannot mix `" + a.str() + "` and `" + b.str() + "`; convert one side with `as`");
            return s;
        }
        if (strict) fail("expected numbers, found `" + a.str() + "` and `" + b.str() + "`");
        return Ty::unknown();
    }

    Ty inferExpr(const Expression* e, Env& env) {
        if (!e) return Ty::voidT();
        if (auto* n = dynamic_cast<const NumberExpr*>(e)) return n->isInteger ? Ty::intT() : Ty::floatT();
        if (auto* l = dynamic_cast<const LiteralExpr*>(e)) {
            if (l->value.holds_alternative<int>()) return Ty::intT();
            if (l->value.holds_alternative<double>()) return Ty::floatT();
            if (l->value.holds_alternative<bool>()) return Ty::boolT();
            if (l->value.holds_alternative<std::string>()) return Ty::strT();
            return Ty::unknown();
        }
        if (dynamic_cast<const BoolExpr*>(e)) return Ty::boolT();
        if (dynamic_cast<const InterpolatedStringExpr*>(e)) return Ty::strT();
        if (dynamic_cast<const InputExpr*>(e)) return Ty::strT();
        if (auto* v = dynamic_cast<const VariableExpr*>(e)) return lookupEnv(env, v->name);
        if (dynamic_cast<const ThisExpr*>(e)) return env.hasThis ? Ty::structT(env.structName) : Ty::unknown();
        if (auto* bin = dynamic_cast<const BinaryExpr*>(e)) {
            Ty l = inferExpr(bin->left.get(), env);
            Ty r = inferExpr(bin->right.get(), env);
            switch (bin->op) {
                case BinaryOp::Equal: case BinaryOp::NotEqual: case BinaryOp::Less:
                case BinaryOp::LessEqual: case BinaryOp::Greater: case BinaryOp::GreaterEqual:
                case BinaryOp::And: case BinaryOp::Or: case BinaryOp::In: case BinaryOp::NotIn:
                    return Ty::boolT();
                case BinaryOp::Add:
                    if (l.k == Ty::Str || r.k == Ty::Str) return Ty::strT();
                    [[fallthrough]];
                default:
                    return unifyNumeric(l, r, isIntLiteral(bin->left.get()), isIntLiteral(bin->right.get()), false);
            }
        }
        if (dynamic_cast<const ChainedComparisonExpr*>(e)) return Ty::boolT();
        if (auto* u = dynamic_cast<const UnaryExpr*>(e)) {
            if (u->op == UnaryOp::Not) return Ty::boolT();
            return inferExpr(u->right.get(), env);
        }
        if (auto* t = dynamic_cast<const TernaryExpr*>(e)) {
            Ty a = inferExpr(t->thenExpr.get(), env);
            Ty c = inferExpr(t->elseExpr.get(), env);
            if (!a.known()) return c;
            if (!c.known()) return a;
            if (a.isNum() && c.isNum())
                return unifyNumeric(a, c, isIntLiteral(t->thenExpr.get()), isIntLiteral(t->elseExpr.get()), false);
            return a;
        }
        if (auto* c = dynamic_cast<const CastExpr*>(e)) return parseType(c->targetType);
        if (auto* li = dynamic_cast<const ListExpr*>(e)) {
            Ty el = Ty::unknown();
            for (size_t i = 0; i < li->elements.size(); ++i) {
                Ty t = inferExpr(li->elements[i].get(), env);
                if (!el.known()) el = t;
                else if (el.isNum() && t.isNum()) el = unifyNumeric(el, t, false, isIntLiteral(li->elements[i].get()), false);
            }
            return el.known() ? Ty::arrayT(el) : Ty::unknown();
        }
        if (auto* ix = dynamic_cast<const IndexExpr*>(e)) {
            Ty o = inferExpr(ix->listExpr.get(), env);
            if (o.k == Ty::Array) return *o.elem;
            if (o.k == Ty::Str) return Ty::strT();
            return Ty::unknown();
        }
        if (auto* sl = dynamic_cast<const SliceExpr*>(e)) return inferExpr(sl->object.get(), env);
        if (auto* g = dynamic_cast<const GetExpr*>(e)) {
            if (auto* ov = dynamic_cast<const VariableExpr*>(g->object.get())) {
                if (enums.count(ov->name) && !lookupEnv(env, ov->name).known()) return Ty::enumT(ov->name);
            }
            Ty o = inferExpr(g->object.get(), env);
            if (o.k == Ty::Struct) {
                auto& si = structInfo(o.name);
                int idx = si.fieldIndex(g->name);
                if (idx >= 0) return si.types[idx];
            }
            if ((o.k == Ty::Array || o.k == Ty::Str) && (g->name == "length" || g->name == "len"))
                return Ty::intT();
            return Ty::unknown();
        }
        if (auto* p = dynamic_cast<const PipeExpr*>(e)) {
            if (auto* fv = dynamic_cast<const VariableExpr*>(p->function.get()))
                return inferCallNamed(fv->name, {inferExpr(p->value.get(), env)}, nullptr, env);
            return Ty::unknown();
        }
        if (auto* c = dynamic_cast<const CallExpr*>(e)) return inferCall(c, env);
        return Ty::unknown();
    }

    Ty inferCall(const CallExpr* c, Env& env) {
        if (auto* v = dynamic_cast<const VariableExpr*>(c->callee.get())) {
            if (structs.count(v->name) && !lookupEnv(env, v->name).known()) return Ty::structT(v->name);
            std::vector<Ty> args;
            for (auto& a : c->arguments) args.push_back(inferExpr(a.get(), env));
            return inferCallNamed(v->name, args, c, env);
        }
        if (auto* g = dynamic_cast<const GetExpr*>(c->callee.get())) {
            std::vector<Ty> args;
            for (auto& a : c->arguments) args.push_back(inferExpr(a.get(), env));
            // Static method: Type.method()
            if (auto* ov = dynamic_cast<const VariableExpr*>(g->object.get())) {
                if (structs.count(ov->name) && !lookupEnv(env, ov->name).known()) {
                    auto& si = structs[ov->name];
                    auto m = si.methods.find(g->name);
                    if (m == si.methods.end()) return Ty::unknown();
                    return inferInstanceReturn(m->second, ov->name, false, args, c);
                }
            }
            Ty o = inferExpr(g->object.get(), env);
            if (o.k == Ty::Struct) {
                auto& si = structInfo(o.name);
                auto m = si.methods.find(g->name);
                if (m == si.methods.end()) return Ty::unknown();
                return inferInstanceReturn(m->second, o.name, true, args, c);
            }
            return builtinMethodType(o, g->name, args);
        }
        return Ty::unknown();
    }

    Ty inferCallNamed(const std::string& name, const std::vector<Ty>& args, const CallExpr* c, Env& env) {
        (void)env;
        auto f = functions.find(name);
        if (f != functions.end()) return inferInstanceReturn(f->second, "", false, args, c);
        auto ex = externs.find(name);
        if (ex != externs.end()) return ex->second.ret;
        return builtinType(name, args);
    }

    // Parameter types of a function instance given (possibly unknown) argument types.
    bool paramTypesFor(const FunctionStmt* fn, const std::vector<Ty>& args, const CallExpr* c,
                       std::vector<Ty>& out, bool forEmit) {
        out.clear();
        size_t n = fn->parameters.size();
        for (size_t i = 0; i < n; ++i) {
            const std::string& ann = i < fn->parameterTypes.size() ? fn->parameterTypes[i] : "";
            if (!ann.empty()) { out.push_back(parseType(ann)); continue; }
            Ty t = i < args.size() ? args[i] : Ty::unknown();
            if (i >= args.size() && i < fn->parameterDefaults.size() && fn->parameterDefaults[i]) {
                Env e;
                t = inferExpr(fn->parameterDefaults[i].get(), e);
            }
            if (!t.known()) {
                if (forEmit) fail("cannot infer the type of parameter `" + fn->parameters[i] + "` of `" +
                                  fn->name + "`; add an annotation (e.g. `" + fn->parameters[i] + ": int`)");
                return false;
            }
            out.push_back(t);
        }
        (void)c;
        return true;
    }

    std::string instanceKey(const FunctionStmt* fn, const std::string& structName, bool hasThis,
                            const std::vector<Ty>& params) {
        std::string k = structName.empty() ? fn->name : structName + (hasThis ? "." : "::") + fn->name;
        k += "(";
        for (size_t i = 0; i < params.size(); ++i) k += (i ? "," : "") + params[i].str();
        return k + ")";
    }

    Ty inferInstanceReturn(const FunctionStmt* fn, const std::string& structName, bool hasThis,
                           const std::vector<Ty>& args, const CallExpr* c) {
        std::vector<Ty> params;
        if (!paramTypesFor(fn, args, c, params, false)) return Ty::unknown();
        std::string key = instanceKey(fn, structName, hasThis, params);
        auto inst = instances.find(key);
        if (inst != instances.end()) return inst->second.ret;
        return inferReturn(fn, structName, hasThis, params, key);
    }

    Ty inferReturn(const FunctionStmt* fn, const std::string& structName, bool hasThis,
                   const std::vector<Ty>& params, const std::string& key) {
        if (!fn->returnType.empty()) return parseType(fn->returnType);
        auto rc = retCache.find(key);
        if (rc != retCache.end()) return rc->second;
        if (inferring.count(key)) return Ty::unknown();  // recursive call: decided by the other returns
        inferring.insert(key);
        Env env;
        env.structName = structName;
        env.hasThis = hasThis;
        env.scopes.emplace_back();
        for (size_t i = 0; i < params.size(); ++i) env.scopes.back()[fn->parameters[i]] = params[i];
        int savedLine = curLine;
        if (fn->body) inferStmt(fn->body.get(), env);
        curLine = savedLine;
        inferring.erase(key);
        Ty result = Ty::voidT();
        bool any = false;
        for (auto& r : env.returns) {
            if (!r.known()) continue;
            if (!any) { result = r; any = true; continue; }
            if (result.isNum() && r.isNum()) result = unifyNumeric(result, r, false, false, false);
        }
        if (!any) {
            // Only value-less returns (void), or only returns we could not type yet.
            for (auto& r : env.returns)
                if (r.k != Ty::Void) return Ty::unknown();
        }
        retCache[key] = result;
        return result;
    }

    void inferStmt(const Statement* s, Env& env) {
        if (!s) return;
        if (auto* bl = dynamic_cast<const BlockStmt*>(s)) {
            env.scopes.emplace_back();
            for (auto& st : bl->statements) inferStmt(st.get(), env);
            env.scopes.pop_back();
        } else if (auto* l = dynamic_cast<const LetStmt*>(s)) {
            env.scopes.back()[l->name] = l->typeAnnotation ? parseType(*l->typeAnnotation)
                                                           : inferExpr(l->expression.get(), env);
        } else if (auto* c = dynamic_cast<const ConstStmt*>(s)) {
            env.scopes.back()[c->name] = parseType(c->typeAnnotation);
        } else if (auto* r = dynamic_cast<const ReturnStmt*>(s)) {
            env.returns.push_back(r->value ? inferExpr(r->value.get(), env) : Ty::voidT());
        } else if (auto* i = dynamic_cast<const IfStmt*>(s)) {
            inferStmt(i->thenBranch.get(), env);
            inferStmt(i->elseBranch.get(), env);
        } else if (auto* w = dynamic_cast<const WhileStmt*>(s)) {
            inferStmt(w->body.get(), env);
        } else if (auto* d = dynamic_cast<const DoWhileStmt*>(s)) {
            inferStmt(d->body.get(), env);
        } else if (auto* lp = dynamic_cast<const LoopStmt*>(s)) {
            inferStmt(lp->body.get(), env);
        } else if (auto* rp = dynamic_cast<const RepeatStmt*>(s)) {
            env.scopes.emplace_back();
            if (!rp->varName.empty()) env.scopes.back()[rp->varName] = inferExpr(rp->count.get(), env);
            inferStmt(rp->body.get(), env);
            env.scopes.pop_back();
        } else if (auto* f = dynamic_cast<const ForStmt*>(s)) {
            env.scopes.emplace_back();
            env.scopes.back()[f->var] = forVarType(f->iterable.get(), env);
            inferStmt(f->body.get(), env);
            env.scopes.pop_back();
        } else if (auto* m = dynamic_cast<const MatchStmt*>(s)) {
            Ty subj = inferExpr(m->expr.get(), env);
            for (auto& arm : m->arms) {
                env.scopes.emplace_back();
                bindPatternTypes(arm.pattern.get(), subj, env);
                inferStmt(arm.body.get(), env);
                env.scopes.pop_back();
            }
        } else if (auto* sw = dynamic_cast<const SwitchStmt*>(s)) {
            for (auto& cs : sw->cases) inferStmt(cs.second.get(), env);
            inferStmt(sw->defaultCase.get(), env);
        }
    }

    void bindPatternTypes(const Pattern* p, const Ty& subj, Env& env) {
        if (auto* v = dynamic_cast<const VariablePattern*>(p)) env.scopes.back()[v->name] = subj;
        else if (auto* g = dynamic_cast<const GuardedPattern*>(p)) bindPatternTypes(g->pattern.get(), subj, env);
    }

    Ty forVarType(const Expression* it, Env& env) {
        if (auto* r = dynamic_cast<const RangeExpr*>(it)) {
            return unifyNumeric(inferExpr(r->start.get(), env), inferExpr(r->end.get(), env),
                                isIntLiteral(r->start.get()), isIntLiteral(r->end.get()), false);
        }
        if (auto* c = dynamic_cast<const CallExpr*>(it)) {
            if (auto* v = dynamic_cast<const VariableExpr*>(c->callee.get()))
                if (v->name == "range" && !functions.count("range")) {
                    Ty t = Ty::intT();
                    bool first = true;
                    for (auto& a : c->arguments) {
                        Ty at = inferExpr(a.get(), env);
                        t = first ? at : unifyNumeric(t, at, false, isIntLiteral(a.get()), false);
                        first = false;
                    }
                    return t;
                }
        }
        Ty t = inferExpr(it, env);
        if (t.k == Ty::Array) return *t.elem;
        if (t.k == Ty::Str) return Ty::strT();
        return Ty::unknown();
    }

    // ---- builtin result types (must match emitBuiltin)
    Ty builtinType(const std::string& name, const std::vector<Ty>& a) {
        auto arg = [&](size_t i) { return i < a.size() ? a[i] : Ty::unknown(); };
        if (name == "len" || name == "str_length" || name == "list_length") return Ty::intT();
        if (name == "str" || name == "core_to_string") return Ty::strT();
        if (name == "int" || name == "core_to_int") return Ty::intT();
        if (name == "float" || name == "core_to_float") return Ty::floatT();
        if (name == "abs" || name == "math_abs") return arg(0).isNum() ? arg(0) : Ty::unknown();
        if (name == "min" || name == "max") return unifyNumeric(arg(0), arg(1), false, false, false);
        static const std::set<std::string> fl = {"sqrt", "sin", "cos", "tan", "exp", "log", "log2", "log10",
            "pow", "atan2", "math_sqrt", "math_sin", "math_cos", "math_tan", "math_pow", "math_floor",
            "math_ceil", "math_round", "math_exp", "math_log", "time", "time_now", "clock", "random",
            "math_random", "hypot", "math_atan2", "math_hypot"};
        if (fl.count(name)) return Ty::floatT();
        if (name == "floor" || name == "ceil" || name == "round" || name == "math_sign" || name == "sign" ||
            name == "str_index_of" || name == "find") return Ty::intT();
        if (name == "math_min" || name == "math_max") return unifyNumeric(arg(0), arg(1), false, false, false);
        if (name == "math_clamp" || name == "clamp")
            return unifyNumeric(unifyNumeric(arg(0), arg(1), false, false, false), arg(2), false, false, false);
        if (name == "math_log10" || name == "log10" || name == "math_asin" || name == "math_acos" ||
            name == "math_atan" || name == "asin" || name == "acos" || name == "atan") return Ty::floatT();
        if (name == "list_sum" || name == "sum") return arg(0).k == Ty::Array ? *arg(0).elem : Ty::unknown();
        if (name == "list_slice" || name == "slice") return arg(0);
        if (name == "assert_eq" || name == "assert_ne") return Ty::voidT();
        if (name == "str_starts_with" || name == "str_ends_with" || name == "list_contains" ||
            name == "str_is_empty" || name == "is_empty") return Ty::boolT();
        if (name == "str_repeat" || name == "repeat" || name == "str_char_at" || name == "char_at") return Ty::strT();
        if (name == "push" || name == "list_push" || name == "sort" || name == "list_sort" ||
            name == "reverse" || name == "list_reverse") return arg(0);
        if (name == "pop" || name == "list_pop") return arg(0).k == Ty::Array ? *arg(0).elem : Ty::unknown();
        if (name == "contains" || name == "str_contains" || name == "io_write_file" ||
            name == "io_append_file" || name == "starts_with" || name == "ends_with") return Ty::boolT();
        if (name == "split" || name == "str_split") return Ty::arrayT(Ty::strT());
        if (name == "join" || name == "str_join" || name == "substring" || name == "str_substring" ||
            name == "trim" || name == "str_trim" || name == "str_upper" || name == "str_lower" ||
            name == "str_replace" || name == "io_read_file" || name == "input" || name == "upper" ||
            name == "lower" || name == "replace") return Ty::strT();
        if (name == "exit" || name == "panic" || name == "time_sleep" || name == "sleep") return Ty::voidT();
        return Ty::unknown();
    }

    Ty builtinMethodType(const Ty& o, const std::string& m, const std::vector<Ty>& args) {
        (void)args;
        if (o.k == Ty::Array) {
            if (m == "len" || m == "length") return Ty::intT();
            if (m == "push" || m == "reverse" || m == "sort") return o;
            if (m == "pop" || m == "first" || m == "last") return *o.elem;
            if (m == "contains" || m == "is_empty") return Ty::boolT();
            if (m == "join") return Ty::strT();
            if (m == "slice" || m == "copy") return o;
        } else if (o.k == Ty::Str) {
            if (m == "len" || m == "length" || m == "find" || m == "index_of") return Ty::intT();
            if (m == "contains" || m == "starts_with" || m == "ends_with" || m == "is_empty") return Ty::boolT();
            if (m == "split" || m == "chars") return Ty::arrayT(Ty::strT());
            if (m == "to_int") return Ty::intT();
            if (m == "to_float") return Ty::floatT();
            return Ty::strT();  // upper, lower, trim, replace, repeat, substring
        } else if (o.isNum()) {
            if (m == "abs") return o;
            if (m == "floor" || m == "ceil" || m == "round") return Ty::intT();
            if (m == "sqrt") return Ty::floatT();
            if (m == "to_string") return Ty::strT();
        }
        return Ty::unknown();
    }

    // Inference using the *current emission* scopes (for decisions during emit).
    Env envFromCurrent() {
        Env env;
        if (cur) {
            env.structName = cur->structName;
            env.hasThis = cur->thisPtr != nullptr;
            for (auto& sc : cur->scopes) {
                env.scopes.emplace_back();
                for (auto& [n, v] : sc.vars) env.scopes.back()[n] = v.t;
            }
        }
        if (env.scopes.empty()) env.scopes.emplace_back();
        return env;
    }

    Ty typeOfNow(const Expression* e) {
        Env env = envFromCurrent();
        return inferExpr(e, env);
    }

    // ======================================================================
    // CONVERSIONS
    // ======================================================================
    llvm::Value* intCast(llvm::Value* v, const Ty& from, const Ty& to) {
        return b->CreateIntCast(v, llType(to), from.sign);
    }

    TV numCast(const TV& v, const Ty& to) {
        if (v.t == to) return v;
        if (v.t.isInt() && to.isInt()) return {intCast(v.v, v.t, to), to};
        if (v.t.isInt() && to.isFloat())
            return {v.t.sign ? b->CreateSIToFP(v.v, llType(to)) : b->CreateUIToFP(v.v, llType(to)), to};
        if (v.t.isFloat() && to.isFloat()) return {b->CreateFPCast(v.v, llType(to)), to};
        if (v.t.isFloat() && to.isInt())
            return {to.sign ? b->CreateFPToSI(v.v, llType(to)) : b->CreateFPToUI(v.v, llType(to)), to};
        fail("cannot convert `" + v.t.str() + "` to `" + to.str() + "`");
    }

    // Implicit conversion: widening only (plus anything -> same type).
    TV implicitConvert(const TV& v, const Ty& to, const std::string& what) {
        if (v.t == to) return v;
        if (v.t.isInt() && to.isInt()) {
            bool widening = to.bits > v.t.bits && (to.sign || !v.t.sign);
            if (widening || (to.bits == v.t.bits && false)) return numCast(v, to);
        }
        if (v.t.isInt() && to.isFloat()) return numCast(v, to);
        if (v.t.isFloat() && to.isFloat() && to.bits > v.t.bits) return numCast(v, to);
        fail("mismatched types in " + what + ": expected `" + to.str() + "`, found `" + v.t.str() + "`" +
             (v.t.isNum() && to.isNum() ? " (convert explicitly with `as " + to.str() + "`)" : ""));
    }

    // Emit `e` as a value of type `to`, typing literals directly in the target type.
    TV emitAs(const Expression* e, const Ty& to, const std::string& what) {
        if (to.isInt() && isIntLiteral(e)) {
            int64_t v = intLiteralValue(e);
            checkIntRange(v, to);
            return {llvm::ConstantInt::get(llType(to), (uint64_t)v, to.sign), to};
        }
        if (to.isFloat() && (isIntLiteral(e) || isFloatLiteral(e))) {
            double d = isIntLiteral(e) ? (double)intLiteralValue(e) : floatLiteralValue(e);
            return {llvm::ConstantFP::get(llType(to), d), to};
        }
        TV v = emitExpr(e, &to);
        return implicitConvert(v, to, what);
    }

    int64_t intLiteralValue(const Expression* e) {
        if (auto* n = dynamic_cast<const NumberExpr*>(e)) return (int64_t)n->value;
        if (auto* l = dynamic_cast<const LiteralExpr*>(e)) return l->value.get<int>();
        if (auto* u = dynamic_cast<const UnaryExpr*>(e)) return -intLiteralValue(u->right.get());
        return 0;
    }
    double floatLiteralValue(const Expression* e) {
        if (auto* n = dynamic_cast<const NumberExpr*>(e)) return n->value;
        if (auto* l = dynamic_cast<const LiteralExpr*>(e)) return l->value.get<double>();
        if (auto* u = dynamic_cast<const UnaryExpr*>(e)) return -floatLiteralValue(u->right.get());
        return 0;
    }

    void checkIntRange(int64_t v, const Ty& t) {
        if (t.bits >= 64) {
            if (!t.sign && v < 0) fail("literal `" + std::to_string(v) + "` out of range for `" + t.str() + "`");
            return;
        }
        int64_t lo = t.sign ? -(int64_t(1) << (t.bits - 1)) : 0;
        int64_t hi = t.sign ? (int64_t(1) << (t.bits - 1)) - 1 : (int64_t(1) << t.bits) - 1;
        if (v < lo || v > hi)
            fail("literal `" + std::to_string(v) + "` out of range for `" + t.str() + "` (" +
                 std::to_string(lo) + ".." + std::to_string(hi) + ")");
    }

    llvm::Value* toBool(const TV& v, const std::string& what) {
        if (v.t.k == Ty::Bool) return v.v;
        if (v.t.isInt()) return b->CreateICmpNE(v.v, llvm::ConstantInt::get(v.v->getType(), 0));
        fail(what + " must be `bool`, found `" + v.t.str() + "`");
    }

    // ---- to string
    llvm::Value* toStr(const TV& v) {
        switch (v.t.k) {
            case Ty::Str: return v.v;
            case Ty::Int:
                if (v.t.sign) return call("yen_i64_to_str", ptrTy(), {i64()}, {intCast(v.v, v.t, Ty::intT())});
                return call("yen_u64_to_str", ptrTy(), {i64()}, {b->CreateZExt(v.v, i64())});
            case Ty::Float:
                return call("yen_f64_to_str", ptrTy(), {f64()}, {b->CreateFPExt(v.v, f64())});
            case Ty::Bool:
                return call("yen_bool_to_str", ptrTy(), {i8()}, {toI8(v.v)});
            case Ty::Enum: {
                auto& ei = enums[v.t.name];
                auto* slot = b->CreateGEP(ei.names->getValueType(), ei.names, {ci64(0), v.v});
                return b->CreateLoad(ptrTy(), slot);
            }
            case Ty::Struct: {
                auto& si = structInfo(v.t.name);
                llvm::Value* s = strConst(v.t.name + "(");
                for (size_t i = 0; i < si.fields.size(); ++i) {
                    std::string label = (i ? ", " : "") + si.fields[i] + ": ";
                    s = concat(s, strConst(label));
                    TV fv(b->CreateExtractValue(v.v, {(unsigned)i}), si.types[i]);
                    s = concat(s, toStr(fv));
                }
                return concat(s, strConst(")"));
            }
            case Ty::Array: {
                llvm::Value* acc = entryAlloca(ptrTy(), "arrstr");
                b->CreateStore(strConst("["), acc);
                forEachElement(v, [&](llvm::Value* idx, const TV& el) {
                    auto* first = b->CreateICmpEQ(idx, ci64(0));
                    llvm::Value* cur = b->CreateLoad(ptrTy(), acc);
                    llvm::Value* sep = b->CreateSelect(first, strConst(""), strConst(", "));
                    cur = concat(cur, sep);
                    b->CreateStore(concat(cur, toStr(el)), acc);
                });
                return concat(b->CreateLoad(ptrTy(), acc), strConst("]"));
            }
            default: break;
        }
        fail("cannot convert `" + v.t.str() + "` to string");
    }

    llvm::Value* concat(llvm::Value* a, llvm::Value* c) {
        return call("yen_str_concat", ptrTy(), {ptrTy(), ptrTy()}, {a, c});
    }

    // ======================================================================
    // ARRAYS
    // ======================================================================
    llvm::Value* arrLen(llvm::Value* arr) {
        return b->CreateLoad(i64(), b->CreateStructGEP(arrayHdrTy, arr, 1), "len");
    }
    llvm::Value* arrData(llvm::Value* arr) {
        return b->CreateLoad(ptrTy(), b->CreateStructGEP(arrayHdrTy, arr, 0), "data");
    }

    llvm::Value* newArray(const Ty& elem, int64_t cap) {
        return call("yen_array_new", ptrTy(), {i64(), i64()}, {ci64(sizeOf(elem)), ci64(cap)});
    }

    // Address of element `idx` with a bounds check (negative index counts from the end).
    llvm::Value* elemPtr(const TV& arr, llvm::Value* idx) {
        llvm::Value* len = arrLen(arr.v);
        auto* bad = b->CreateICmpUGE(idx, len);
        auto* badBB = llvm::BasicBlock::Create(*ctx, "oob", cur->fn);
        auto* okBB = llvm::BasicBlock::Create(*ctx, "inb", cur->fn);
        b->CreateCondBr(bad, badBB, okBB, llvm::MDBuilder(*ctx).createBranchWeights(1, 1 << 20));
        b->SetInsertPoint(badBB);
        auto* f = rt("yen_panic_bounds", llvm::Type::getVoidTy(*ctx), {i64(), i64(), i64()});
        f->setDoesNotReturn();
        b->CreateCall(f, {idx, len, lineConst()});
        b->CreateUnreachable();
        b->SetInsertPoint(okBB);
        return b->CreateInBoundsGEP(llType(*arr.t.elem), arrData(arr.v), idx);
    }

    llvm::Value* indexValue(const Expression* e) {
        TV i = emitExpr(e);
        if (!i.t.isInt()) fail("array index must be an integer, found `" + i.t.str() + "`");
        return intCast(i.v, i.t, Ty::intT());
    }

    void arrPush(const TV& arr, const TV& val) {
        const Ty& et = *arr.t.elem;
        TV v = implicitConvert(val, et, "push");
        llvm::Value* slot = call("yen_array_push_slot", ptrTy(), {ptrTy(), i64()}, {arr.v, ci64(sizeOf(et))});
        b->CreateStore(v.v, slot);
    }

    void forEachElement(const TV& arr, const std::function<void(llvm::Value*, const TV&)>& body) {
        auto* idxA = entryAlloca(i64(), "i");
        b->CreateStore(ci64(0), idxA);
        auto* condBB = llvm::BasicBlock::Create(*ctx, "each.cond", cur->fn);
        auto* bodyBB = llvm::BasicBlock::Create(*ctx, "each.body", cur->fn);
        auto* endBB = llvm::BasicBlock::Create(*ctx, "each.end", cur->fn);
        b->CreateBr(condBB);
        b->SetInsertPoint(condBB);
        llvm::Value* idx = b->CreateLoad(i64(), idxA);
        b->CreateCondBr(b->CreateICmpSLT(idx, arrLen(arr.v)), bodyBB, endBB);
        b->SetInsertPoint(bodyBB);
        const Ty& et = *arr.t.elem;
        llvm::Value* p = b->CreateInBoundsGEP(llType(et), arrData(arr.v), idx);
        body(idx, TV(b->CreateLoad(llType(et), p), et));
        b->CreateStore(b->CreateAdd(idx, ci64(1)), idxA);
        b->CreateBr(condBB);
        b->SetInsertPoint(endBB);
    }

    // ======================================================================
    // EQUALITY / COMPARISON
    // ======================================================================
    llvm::Value* emitEq(TV l, TV r, const Expression* le, const Expression* re) {
        if (l.t.isNum() && r.t.isNum()) {
            Ty t = unifyNumeric(l.t, r.t, isIntLiteral(le), isIntLiteral(re), true);
            l = numCast(l, t);
            r = numCast(r, t);
            return t.isFloat() ? b->CreateFCmpOEQ(l.v, r.v) : b->CreateICmpEQ(l.v, r.v);
        }
        if (l.t != r.t) fail("cannot compare `" + l.t.str() + "` with `" + r.t.str() + "`");
        switch (l.t.k) {
            case Ty::Bool: case Ty::Enum: return b->CreateICmpEQ(l.v, r.v);
            case Ty::Str: {
                llvm::Value* c = call("yen_str_cmp", i64(), {ptrTy(), ptrTy()}, {l.v, r.v});
                return b->CreateICmpEQ(c, ci64(0));
            }
            case Ty::Struct: {
                auto& si = structInfo(l.t.name);
                llvm::Value* acc = b->getTrue();
                for (size_t i = 0; i < si.fields.size(); ++i) {
                    TV a(b->CreateExtractValue(l.v, {(unsigned)i}), si.types[i]);
                    TV c(b->CreateExtractValue(r.v, {(unsigned)i}), si.types[i]);
                    acc = b->CreateAnd(acc, emitEq(a, c, nullptr, nullptr));
                }
                return acc;
            }
            default: break;
        }
        fail("`==` is not supported for `" + l.t.str() + "`");
    }

    llvm::Value* emitCompare(BinaryOp op, TV l, TV r, const Expression* le, const Expression* re) {
        if (op == BinaryOp::Equal) return emitEq(l, r, le, re);
        if (op == BinaryOp::NotEqual) return b->CreateNot(emitEq(l, r, le, re));
        if (l.t.k == Ty::Str && r.t.k == Ty::Str) {
            llvm::Value* c = call("yen_str_cmp", i64(), {ptrTy(), ptrTy()}, {l.v, r.v});
            l = TV(c, Ty::intT());
            r = TV(ci64(0), Ty::intT());
        }
        if (!l.t.isNum() || !r.t.isNum())
            fail("cannot order `" + l.t.str() + "` and `" + r.t.str() + "`");
        Ty t = unifyNumeric(l.t, r.t, isIntLiteral(le), isIntLiteral(re), true);
        l = numCast(l, t);
        r = numCast(r, t);
        if (t.isFloat()) {
            switch (op) {
                case BinaryOp::Less: return b->CreateFCmpOLT(l.v, r.v);
                case BinaryOp::LessEqual: return b->CreateFCmpOLE(l.v, r.v);
                case BinaryOp::Greater: return b->CreateFCmpOGT(l.v, r.v);
                default: return b->CreateFCmpOGE(l.v, r.v);
            }
        }
        bool s = t.sign;
        switch (op) {
            case BinaryOp::Less: return s ? b->CreateICmpSLT(l.v, r.v) : b->CreateICmpULT(l.v, r.v);
            case BinaryOp::LessEqual: return s ? b->CreateICmpSLE(l.v, r.v) : b->CreateICmpULE(l.v, r.v);
            case BinaryOp::Greater: return s ? b->CreateICmpSGT(l.v, r.v) : b->CreateICmpUGT(l.v, r.v);
            default: return s ? b->CreateICmpSGE(l.v, r.v) : b->CreateICmpUGE(l.v, r.v);
        }
    }

    // ======================================================================
    // EXPRESSIONS
    // ======================================================================
    TV emitExpr(const Expression* e, const Ty* hint = nullptr) {
        if (!e) fail("missing expression");
        if (auto* n = dynamic_cast<const NumberExpr*>(e)) {
            if (n->isInteger) {
                if (hint && hint->isInt()) {
                    checkIntRange((int64_t)n->value, *hint);
                    return {llvm::ConstantInt::get(llType(*hint), (uint64_t)(int64_t)n->value, hint->sign), *hint};
                }
                return {ci64((int64_t)n->value), Ty::intT()};
            }
            if (hint && hint->isFloat()) return {llvm::ConstantFP::get(llType(*hint), n->value), *hint};
            return {llvm::ConstantFP::get(f64(), n->value), Ty::floatT()};
        }
        if (auto* l = dynamic_cast<const LiteralExpr*>(e)) {
            if (l->value.holds_alternative<int>()) return {ci64(l->value.get<int>()), Ty::intT()};
            if (l->value.holds_alternative<double>())
                return {llvm::ConstantFP::get(f64(), l->value.get<double>()), Ty::floatT()};
            if (l->value.holds_alternative<bool>()) return {b->getInt1(l->value.get<bool>()), Ty::boolT()};
            if (l->value.holds_alternative<std::string>())
                return {strConst(l->value.get<std::string>()), Ty::strT()};
            fail("unsupported literal");
        }
        if (auto* bo = dynamic_cast<const BoolExpr*>(e)) return {b->getInt1(bo->value), Ty::boolT()};
        if (auto* is = dynamic_cast<const InterpolatedStringExpr*>(e)) return emitInterpolated(is);
        if (auto* in = dynamic_cast<const InputExpr*>(e)) {
            llvm::Value* s = call("yen_read_line", ptrTy(), {ptrTy()}, {strConst(in->prompt)});
            if (in->type == "int") return {call("yen_str_to_i64", i64(), {ptrTy(), i64()}, {s, lineConst()}), Ty::intT()};
            return {s, Ty::strT()};
        }
        if (auto* v = dynamic_cast<const VariableExpr*>(e)) {
            VarRef r;
            if (lookupVar(v->name, r)) return {b->CreateLoad(llType(r.t), r.ptr, v->name), r.t};
            if (functions.count(v->name))
                fail("functions are not first-class values in yenc yet (`" + v->name + "`)");
            fail("cannot find value `" + v->name + "` in this scope");
        }
        if (dynamic_cast<const ThisExpr*>(e)) {
            if (!cur->thisPtr) fail("`this` used outside of a method");
            Ty t = Ty::structT(cur->structName);
            return {b->CreateLoad(llType(t), cur->thisPtr, "this"), t};
        }
        if (auto* bin = dynamic_cast<const BinaryExpr*>(e)) return emitBinary(bin, hint);
        if (auto* cc = dynamic_cast<const ChainedComparisonExpr*>(e)) {
            std::vector<TV> vals;
            for (auto& o : cc->operands) vals.push_back(emitExpr(o.get()));
            llvm::Value* acc = b->getTrue();
            for (size_t i = 0; i < cc->operators.size(); ++i)
                acc = b->CreateAnd(acc, emitCompare(cc->operators[i], vals[i], vals[i + 1],
                                                    cc->operands[i].get(), cc->operands[i + 1].get()));
            return {acc, Ty::boolT()};
        }
        if (auto* u = dynamic_cast<const UnaryExpr*>(e)) {
            if (u->op == UnaryOp::Neg && (isIntLiteral(u->right.get()) || isFloatLiteral(u->right.get()))) {
                // Fold negative literals so `-128` fits in i8.
                if (isIntLiteral(e)) {
                    Ty t = hint && hint->isInt() ? *hint : Ty::intT();
                    int64_t val = intLiteralValue(e);
                    checkIntRange(val, t);
                    return {llvm::ConstantInt::get(llType(t), (uint64_t)val, t.sign), t};
                }
                Ty t = hint && hint->isFloat() ? *hint : Ty::floatT();
                return {llvm::ConstantFP::get(llType(t), floatLiteralValue(e)), t};
            }
            TV r = emitExpr(u->right.get(), hint);
            switch (u->op) {
                case UnaryOp::Not: return {b->CreateNot(toBool(r, "operand of `!`")), Ty::boolT()};
                case UnaryOp::Neg:
                    if (r.t.isFloat()) return {b->CreateFNeg(r.v), r.t};
                    if (r.t.isInt()) return {b->CreateNeg(r.v), r.t};
                    fail("cannot negate `" + r.t.str() + "`");
                case UnaryOp::BitNot:
                    if (!r.t.isInt()) fail("`~` needs an integer, found `" + r.t.str() + "`");
                    return {b->CreateNot(r.v), r.t};
            }
        }
        if (auto* t = dynamic_cast<const TernaryExpr*>(e)) return emitTernary(t, hint);
        if (auto* c = dynamic_cast<const CastExpr*>(e)) return emitCast(c);
        if (auto* li = dynamic_cast<const ListExpr*>(e)) return emitList(li, hint);
        if (auto* ix = dynamic_cast<const IndexExpr*>(e)) {
            TV o = emitExpr(ix->listExpr.get());
            if (o.t.k == Ty::Array) {
                llvm::Value* p = elemPtr(o, indexValue(ix->indexExpr.get()));
                return {b->CreateLoad(llType(*o.t.elem), p), *o.t.elem};
            }
            if (o.t.k == Ty::Str) {
                llvm::Value* idx = indexValue(ix->indexExpr.get());
                return {call("yen_str_char_at", ptrTy(), {ptrTy(), i64(), i64()}, {o.v, idx, lineConst()}), Ty::strT()};
            }
            fail("cannot index into a value of type `" + o.t.str() + "`");
        }
        if (auto* sl = dynamic_cast<const SliceExpr*>(e)) {
            TV o = emitExpr(sl->object.get());
            llvm::Value* st = sl->start ? indexValue(sl->start.get()) : ci64(0);
            llvm::Value* en = sl->end ? indexValue(sl->end.get()) : ci64(0);
            llvm::Value* has = llvm::ConstantInt::get(i8(), sl->end ? 1 : 0);
            if (o.t.k == Ty::Str)
                return {call("yen_str_slice", ptrTy(), {ptrTy(), i64(), i64(), i8()}, {o.v, st, en, has}), o.t};
            if (o.t.k == Ty::Array)
                return {call("yen_array_slice", ptrTy(), {ptrTy(), i64(), i64(), i64(), i8()},
                             {o.v, ci64(sizeOf(*o.t.elem)), st, en, has}), o.t};
            fail("cannot slice a value of type `" + o.t.str() + "`");
        }
        if (auto* g = dynamic_cast<const GetExpr*>(e)) {
            if (auto* ov = dynamic_cast<const VariableExpr*>(g->object.get())) {
                VarRef dummy;
                if (enums.count(ov->name) && !lookupVar(ov->name, dummy)) {
                    auto& ei = enums[ov->name];
                    for (size_t i = 0; i < ei.variants.size(); ++i)
                        if (ei.variants[i] == g->name) return {ci64((int64_t)i), Ty::enumT(ov->name)};
                    fail("enum `" + ov->name + "` has no variant `" + g->name + "`");
                }
            }
            auto lv = emitLValue(g->object.get());
            if (lv.t.k == Ty::Struct) {
                auto& si = structInfo(lv.t.name);
                int idx = si.fieldIndex(g->name);
                if (idx < 0) fail("struct `" + lv.t.name + "` has no field `" + g->name + "`");
                llvm::Value* p = b->CreateStructGEP(si.llty, lv.ptr, idx);
                return {b->CreateLoad(llType(si.types[idx]), p, g->name), si.types[idx]};
            }
            if ((lv.t.k == Ty::Array || lv.t.k == Ty::Str) && (g->name == "length" || g->name == "len")) {
                TV o(b->CreateLoad(llType(lv.t), lv.ptr), lv.t);
                return builtinMethod(o, g->name, {}, nullptr);
            }
            fail("no field `" + g->name + "` on type `" + lv.t.str() + "`");
        }
        if (auto* p = dynamic_cast<const PipeExpr*>(e)) {
            auto* fv = dynamic_cast<const VariableExpr*>(p->function.get());
            if (!fv) fail("the right side of `|>` must be a function name in yenc");
            std::vector<TV> args{emitExpr(p->value.get())};
            return callNamed(fv->name, args, nullptr);
        }
        if (auto* c = dynamic_cast<const CallExpr*>(e)) return emitCall(c);
        if (dynamic_cast<const LambdaExpr*>(e))
            fail("lambdas/closures are not supported by yenc yet; use a named `func`");
        if (dynamic_cast<const RangeExpr*>(e))
            fail("ranges can only be used in `for` loops in yenc");
        if (dynamic_cast<const MapExpr*>(e))
            fail("maps are not supported by yenc yet; use a struct or arrays");
        fail("this expression is not supported by yenc yet");
    }

    TV emitBinary(const BinaryExpr* bin, const Ty* hint) {
        BinaryOp op = bin->op;
        if (op == BinaryOp::And || op == BinaryOp::Or) {
            TV l = emitExpr(bin->left.get());
            llvm::Value* lb = toBool(l, "operand of `&&`/`||`");
            llvm::BasicBlock* lhsBB = b->GetInsertBlock();
            auto* rhsBB = llvm::BasicBlock::Create(*ctx, op == BinaryOp::And ? "and.rhs" : "or.rhs", cur->fn);
            auto* endBB = llvm::BasicBlock::Create(*ctx, "logic.end", cur->fn);
            if (op == BinaryOp::And) b->CreateCondBr(lb, rhsBB, endBB);
            else b->CreateCondBr(lb, endBB, rhsBB);
            b->SetInsertPoint(rhsBB);
            llvm::Value* rb = toBool(emitExpr(bin->right.get()), "operand of `&&`/`||`");
            llvm::BasicBlock* rhsEnd = b->GetInsertBlock();
            b->CreateBr(endBB);
            b->SetInsertPoint(endBB);
            auto* phi = b->CreatePHI(i1(), 2);
            phi->addIncoming(b->getInt1(op == BinaryOp::Or), lhsBB);
            phi->addIncoming(rb, rhsEnd);
            return {phi, Ty::boolT()};
        }

        if (!isArith(op) || (hint && !hint->isNum())) hint = nullptr;
        // Let a literal operand take the type of the other side (u8 + 1 stays u8).
        const Expression* le = bin->left.get();
        const Expression* re = bin->right.get();
        TV l, r;
        if (isIntLiteral(le) && !isIntLiteral(re)) {
            r = emitExpr(re, hint);
            l = r.t.isNum() ? emitAs(le, r.t, "expression") : emitExpr(le);
        } else if (isIntLiteral(re) && !isIntLiteral(le)) {
            l = emitExpr(le, hint);
            r = l.t.isNum() ? emitAs(re, l.t, "expression") : emitExpr(re);
        } else {
            l = emitExpr(le, hint);
            r = emitExpr(re, hint);
        }
        return binaryValues(op, l, r, le, re);
    }

    static bool isArith(BinaryOp op) {
        switch (op) {
            case BinaryOp::Add: case BinaryOp::Sub: case BinaryOp::Mul: case BinaryOp::Div:
            case BinaryOp::Mod: case BinaryOp::Pow: case BinaryOp::BitAnd: case BinaryOp::BitOr:
            case BinaryOp::BitXor: case BinaryOp::Shl: case BinaryOp::Shr: return true;
            default: return false;
        }
    }

    TV binaryValues(BinaryOp op, TV l, TV r, const Expression* le, const Expression* re) {
        switch (op) {
            case BinaryOp::Equal: case BinaryOp::NotEqual: case BinaryOp::Less:
            case BinaryOp::LessEqual: case BinaryOp::Greater: case BinaryOp::GreaterEqual:
                return {emitCompare(op, l, r, le, re), Ty::boolT()};
            case BinaryOp::In: case BinaryOp::NotIn: {
                llvm::Value* res = emitContains(r, l);
                return {op == BinaryOp::In ? res : b->CreateNot(res), Ty::boolT()};
            }
            default: break;
        }
        if (op == BinaryOp::Add && (l.t.k == Ty::Str || r.t.k == Ty::Str))
            return {concat(toStr(l), toStr(r)), Ty::strT()};
        if (op == BinaryOp::Mul && l.t.k == Ty::Str && r.t.isInt())
            return {call("yen_str_repeat", ptrTy(), {ptrTy(), i64()}, {l.v, intCast(r.v, r.t, Ty::intT())}), Ty::strT()};
        if (!l.t.isNum() || !r.t.isNum())
            fail("unsupported operand types for binary operator: `" + l.t.str() + "` and `" + r.t.str() + "`");
        Ty t = unifyNumeric(l.t, r.t, isIntLiteral(le), isIntLiteral(re), true);
        l = numCast(l, t);
        r = numCast(r, t);
        bool fl = t.isFloat();
        switch (op) {
            case BinaryOp::Add: return {fl ? b->CreateFAdd(l.v, r.v) : b->CreateAdd(l.v, r.v), t};
            case BinaryOp::Sub: return {fl ? b->CreateFSub(l.v, r.v) : b->CreateSub(l.v, r.v), t};
            case BinaryOp::Mul: return {fl ? b->CreateFMul(l.v, r.v) : b->CreateMul(l.v, r.v), t};
            case BinaryOp::Div:
            case BinaryOp::Mod: {
                if (fl) return {op == BinaryOp::Div ? b->CreateFDiv(l.v, r.v) : b->CreateFRem(l.v, r.v), t};
                if (!llvm::isa<llvm::ConstantInt>(r.v) || llvm::cast<llvm::ConstantInt>(r.v)->isZero())
                    panicIf(b->CreateICmpEQ(r.v, llvm::ConstantInt::get(r.v->getType(), 0)),
                            op == BinaryOp::Div ? "attempt to divide by zero"
                                                : "attempt to calculate the remainder with a divisor of zero");
                if (op == BinaryOp::Div)
                    return {t.sign ? b->CreateSDiv(l.v, r.v) : b->CreateUDiv(l.v, r.v), t};
                return {t.sign ? b->CreateSRem(l.v, r.v) : b->CreateURem(l.v, r.v), t};
            }
            case BinaryOp::Pow: {
                if (fl) {
                    auto* f = llvm::Intrinsic::getDeclaration(mod.get(), llvm::Intrinsic::pow, {llType(t)});
                    return {b->CreateCall(f, {l.v, r.v}), t};
                }
                llvm::Value* res = call("yen_ipow", i64(), {i64(), i64()},
                                        {intCast(l.v, t, Ty::intT()), intCast(r.v, t, Ty::intT())});
                return {intCast(res, Ty::intT(), t), t};
            }
            case BinaryOp::BitAnd: case BinaryOp::BitOr: case BinaryOp::BitXor:
            case BinaryOp::Shl: case BinaryOp::Shr: {
                if (fl) fail("bitwise operators need integers, found `" + t.str() + "`");
                switch (op) {
                    case BinaryOp::BitAnd: return {b->CreateAnd(l.v, r.v), t};
                    case BinaryOp::BitOr: return {b->CreateOr(l.v, r.v), t};
                    case BinaryOp::BitXor: return {b->CreateXor(l.v, r.v), t};
                    case BinaryOp::Shl: return {b->CreateShl(l.v, r.v), t};
                    default: return {t.sign ? b->CreateAShr(l.v, r.v) : b->CreateLShr(l.v, r.v), t};
                }
            }
            default: break;
        }
        fail("unsupported binary operator");
    }

    llvm::Value* emitContains(const TV& coll, const TV& item) {
        if (coll.t.k == Ty::Str) {
            if (item.t.k != Ty::Str) fail("`in` on a string needs a string on the left");
            return fromI8(call("yen_str_contains", i8(), {ptrTy(), ptrTy()}, {coll.v, item.v}));
        }
        if (coll.t.k == Ty::Array) {
            auto* found = entryAlloca(i1(), "found");
            b->CreateStore(b->getFalse(), found);
            forEachElement(coll, [&](llvm::Value*, const TV& el) {
                llvm::Value* eq = emitEq(el, item, nullptr, nullptr);
                b->CreateStore(b->CreateOr(b->CreateLoad(i1(), found), eq), found);
            });
            return b->CreateLoad(i1(), found);
        }
        fail("`in` needs an array or a string, found `" + coll.t.str() + "`");
    }

    TV emitTernary(const TernaryExpr* t, const Ty* hint) {
        Ty want = typeOfNow(t);
        if (hint && hint->known()) want = *hint;
        llvm::Value* c = toBool(emitExpr(t->condition.get()), "ternary condition");
        auto* thenBB = llvm::BasicBlock::Create(*ctx, "tern.then", cur->fn);
        auto* elseBB = llvm::BasicBlock::Create(*ctx, "tern.else", cur->fn);
        auto* endBB = llvm::BasicBlock::Create(*ctx, "tern.end", cur->fn);
        b->CreateCondBr(c, thenBB, elseBB);
        b->SetInsertPoint(thenBB);
        TV a = want.known() ? emitAs(t->thenExpr.get(), want, "ternary branch") : emitExpr(t->thenExpr.get());
        auto* aEnd = b->GetInsertBlock();
        b->CreateBr(endBB);
        b->SetInsertPoint(elseBB);
        TV z = emitAs(t->elseExpr.get(), a.t, "ternary branch");
        auto* zEnd = b->GetInsertBlock();
        b->CreateBr(endBB);
        b->SetInsertPoint(endBB);
        auto* phi = b->CreatePHI(llType(a.t), 2);
        phi->addIncoming(a.v, aEnd);
        phi->addIncoming(z.v, zEnd);
        return {phi, a.t};
    }

    TV emitCast(const CastExpr* c) {
        Ty to = parseType(c->targetType);
        // Explicit casts wrap/truncate like Rust's `as` (300 as u8 == 44).
        TV v = emitExpr(c->expression.get());
        return castValue(v, to);
    }

    TV castValue(const TV& v, const Ty& to) {
        if (v.t == to) return v;
        if (to.k == Ty::Str) return {toStr(v), to};
        if (v.t.isNum() && to.isNum()) return numCast(v, to);
        if (v.t.k == Ty::Bool && to.isNum()) return numCast(TV(b->CreateZExt(v.v, i8()), Ty::intT(8, false)), to);
        if (v.t.k == Ty::Enum && to.isInt()) return numCast(TV(v.v, Ty::intT()), to);
        if (v.t.isNum() && to.k == Ty::Bool) return {toBool(v.t.isFloat() ? numCast(v, Ty::intT()) : v, "cast"), to};
        if (v.t.k == Ty::Str && to.isInt())
            return numCast(TV(call("yen_str_to_i64", i64(), {ptrTy(), i64()}, {v.v, lineConst()}), Ty::intT()), to);
        if (v.t.k == Ty::Str && to.isFloat())
            return numCast(TV(call("yen_str_to_f64", f64(), {ptrTy(), i64()}, {v.v, lineConst()}), Ty::floatT()), to);
        fail("cannot cast `" + v.t.str() + "` as `" + to.str() + "`");
    }

    TV emitList(const ListExpr* li, const Ty* hint) {
        Ty elem = Ty::unknown();
        if (hint && hint->k == Ty::Array) elem = *hint->elem;
        if (!elem.known()) {
            Ty t = typeOfNow(li);
            if (t.k == Ty::Array) elem = *t.elem;
        }
        if (!elem.known()) {
            if (li->elements.empty())
                fail("cannot infer the element type of `[]`; annotate it (e.g. `let xs: [int] = [];`)");
            fail("cannot infer the element type of this array literal");
        }
        Ty at = Ty::arrayT(elem);
        llvm::Value* arr = newArray(elem, (int64_t)li->elements.size());
        TV a(arr, at);
        for (auto& el : li->elements) {
            if (dynamic_cast<const SpreadExpr*>(el.get())) fail("spread `...` is not supported by yenc yet");
            arrPush(a, emitAs(el.get(), elem, "array element"));
        }
        return a;
    }

    TV emitInterpolated(const InterpolatedStringExpr* is) {
        auto& parts = interpParts(is);
        llvm::Value* acc = nullptr;
        for (auto& [text, expr] : parts) {
            llvm::Value* piece = expr ? toStr(emitExpr(expr.get())) : strConst(text);
            acc = acc ? concat(acc, piece) : piece;
        }
        return {acc ? acc : strConst(""), Ty::strT()};
    }

    std::vector<std::pair<std::string, std::unique_ptr<Expression>>>& interpParts(const InterpolatedStringExpr* is) {
        auto it = interpCache.find(is);
        if (it != interpCache.end()) return it->second;
        auto& parts = interpCache[is];
        const std::string& src = is->raw;
        size_t pos = 0;
        while (true) {
            size_t start = src.find("${", pos);
            if (start == std::string::npos) {
                if (pos < src.size()) parts.emplace_back(src.substr(pos), nullptr);
                break;
            }
            if (start > pos) parts.emplace_back(src.substr(pos, start - pos), nullptr);
            size_t depth = 1, i = start + 2;
            while (i < src.size() && depth > 0) {
                if (src[i] == '{') depth++;
                else if (src[i] == '}') depth--;
                if (depth > 0) i++;
            }
            if (depth != 0) fail("unterminated `${` in string interpolation");
            std::string text = src.substr(start + 2, i - start - 2);
            Lexer lx(text);
            auto toks = lx.tokenize();
            Parser p(toks);
            auto ex = p.parseExpression();
            if (p.hadError() || !ex) fail("invalid expression in string interpolation: `" + text + "`");
            parts.emplace_back("", std::move(ex));
            pos = i + 1;
        }
        return parts;
    }

    // ---- lvalues
    struct LV { llvm::Value* ptr; Ty t; };

    LV emitLValue(const Expression* e) {
        if (auto* v = dynamic_cast<const VariableExpr*>(e)) {
            VarRef r;
            if (lookupVar(v->name, r)) return {r.ptr, r.t};
            fail("cannot find value `" + v->name + "` in this scope");
        }
        if (dynamic_cast<const ThisExpr*>(e)) {
            if (!cur->thisPtr) fail("`this` used outside of a method");
            return {cur->thisPtr, Ty::structT(cur->structName)};
        }
        if (auto* g = dynamic_cast<const GetExpr*>(e)) {
            bool isEnum = false;
            if (auto* ov = dynamic_cast<const VariableExpr*>(g->object.get())) {
                VarRef dummy;
                isEnum = enums.count(ov->name) && !lookupVar(ov->name, dummy);
            }
            if (!isEnum) {
                LV base = emitLValue(g->object.get());
                if (base.t.k == Ty::Struct) {
                    auto& si = structInfo(base.t.name);
                    int idx = si.fieldIndex(g->name);
                    if (idx < 0) fail("struct `" + base.t.name + "` has no field `" + g->name + "`");
                    return {b->CreateStructGEP(si.llty, base.ptr, idx), si.types[idx]};
                }
                fail("no field `" + g->name + "` on type `" + base.t.str() + "`");
            }
        }
        if (auto* ix = dynamic_cast<const IndexExpr*>(e)) {
            TV o = emitExpr(ix->listExpr.get());
            if (o.t.k == Ty::Array) return {elemPtr(o, indexValue(ix->indexExpr.get())), *o.t.elem};
            if (o.t.k == Ty::Str) fail("strings are immutable; build a new string instead");
        }
        TV v = emitExpr(e);
        if (v.t.k == Ty::Void) fail("expression has no value");
        auto* tmp = entryAlloca(llType(v.t), "tmp");
        b->CreateStore(v.v, tmp);
        return {tmp, v.t};
    }

    // ======================================================================
    // CALLS
    // ======================================================================
    // Evaluates call arguments for a user function, honoring named arguments,
    // defaults and parameter annotations.
    std::vector<TV> evalArgs(const FunctionStmt* fn, const CallExpr* c) {
        size_t n = fn->parameters.size();
        std::vector<const Expression*> slots(n, nullptr);
        size_t pos = 0;
        for (size_t i = 0; i < c->arguments.size(); ++i) {
            std::string nm = i < c->argumentNames.size() ? c->argumentNames[i] : "";
            if (dynamic_cast<const SpreadExpr*>(c->arguments[i].get())) fail("spread arguments are not supported by yenc yet");
            if (nm.empty()) {
                if (pos >= n) fail("`" + fn->name + "` takes " + std::to_string(n) + " argument(s) but more were supplied");
                slots[pos++] = c->arguments[i].get();
            } else {
                size_t k = 0;
                while (k < n && fn->parameters[k] != nm) ++k;
                if (k == n) fail("`" + fn->name + "` has no parameter named `" + nm + "`");
                if (slots[k]) fail("argument `" + nm + "` given twice");
                slots[k] = c->arguments[i].get();
            }
        }
        std::vector<TV> out;
        for (size_t i = 0; i < n; ++i) {
            const Expression* ex = slots[i];
            if (!ex && i < fn->parameterDefaults.size()) ex = fn->parameterDefaults[i].get();
            if (!ex) fail("missing argument `" + fn->parameters[i] + "` in call to `" + fn->name + "`");
            const std::string& ann = i < fn->parameterTypes.size() ? fn->parameterTypes[i] : "";
            if (!ann.empty()) out.push_back(emitAs(ex, parseType(ann), "argument `" + fn->parameters[i] + "`"));
            else out.push_back(emitExpr(ex));
        }
        return out;
    }

    TV emitCall(const CallExpr* c) {
        if (auto* v = dynamic_cast<const VariableExpr*>(c->callee.get())) {
            VarRef dummy;
            bool shadowed = lookupVar(v->name, dummy);
            if (!shadowed && structs.count(v->name)) return emitConstructor(v->name, c);
            if (!shadowed && functions.count(v->name)) {
                const FunctionStmt* fn = functions[v->name];
                std::vector<TV> args = evalArgs(fn, c);
                return callInstance(fn, "", nullptr, args);
            }
            std::vector<TV> args;
            for (size_t i = 0; i < c->arguments.size(); ++i) {
                if (!c->argumentNames.empty() && !c->argumentNames[i].empty())
                    fail("named arguments are only supported for YEN functions and structs");
                args.push_back(emitExpr(c->arguments[i].get()));
            }
            return callNamed(v->name, args, c);
        }
        if (auto* g = dynamic_cast<const GetExpr*>(c->callee.get())) {
            // Static method: Type.method(...)
            if (auto* ov = dynamic_cast<const VariableExpr*>(g->object.get())) {
                VarRef dummy;
                if (structs.count(ov->name) && !lookupVar(ov->name, dummy)) {
                    auto& si = structs[ov->name];
                    auto m = si.methods.find(g->name);
                    if (m == si.methods.end()) fail("struct `" + ov->name + "` has no method `" + g->name + "`");
                    std::vector<TV> args = evalArgs(m->second, c);
                    return callInstance(m->second, ov->name, nullptr, args, /*isStatic=*/true);
                }
            }
            LV obj = emitLValue(g->object.get());
            if (obj.t.k == Ty::Struct) {
                auto& si = structInfo(obj.t.name);
                auto m = si.methods.find(g->name);
                if (m == si.methods.end()) fail("struct `" + obj.t.name + "` has no method `" + g->name + "`");
                std::vector<TV> args = evalArgs(m->second, c);
                return callInstance(m->second, obj.t.name, obj.ptr, args);
            }
            TV o(b->CreateLoad(llType(obj.t), obj.ptr), obj.t);
            std::vector<TV> args;
            for (auto& a : c->arguments) args.push_back(emitExpr(a.get(), o.t.k == Ty::Array ? o.t.elem.get() : nullptr));
            return builtinMethod(o, g->name, args, c);
        }
        fail("only named functions and methods can be called in yenc");
    }

    TV callNamed(const std::string& name, std::vector<TV> args, const CallExpr* c) {
        auto f = functions.find(name);
        if (f != functions.end()) {
            if (args.size() != f->second->parameters.size())
                fail("`" + name + "` takes " + std::to_string(f->second->parameters.size()) + " argument(s)");
            for (size_t i = 0; i < args.size(); ++i) {
                const std::string& ann = i < f->second->parameterTypes.size() ? f->second->parameterTypes[i] : "";
                if (!ann.empty()) args[i] = implicitConvert(args[i], parseType(ann), "argument");
            }
            return callInstance(f->second, "", nullptr, args);
        }
        auto ex = externs.find(name);
        if (ex != externs.end()) return callExtern(name, ex->second, args);
        TV r;
        if (emitBuiltin(name, args, r)) return r;
        (void)c;
        fail("cannot find function `" + name + "`");
    }

    TV callExtern(const std::string& name, ExternFn& ef, std::vector<TV>& args) {
        if (args.size() < ef.params.size() || (!ef.vararg && args.size() != ef.params.size()))
            fail("extern `" + name + "` takes " + std::to_string(ef.params.size()) + " argument(s)");
        std::vector<llvm::Value*> vs;
        for (size_t i = 0; i < args.size(); ++i) {
            if (i < ef.params.size()) {
                const Ty& pt = ef.params[i];
                if (pt.isNum() && args[i].t.isNum()) vs.push_back(numCast(args[i], pt).v);
                else vs.push_back(implicitConvert(args[i], pt, "argument of `" + name + "`").v);
            } else {
                // C variadic promotions: ints -> i64 here (callers use %lld), floats -> double.
                TV a = args[i];
                if (a.t.isFloat()) a = numCast(a, Ty::floatT());
                else if (a.t.k == Ty::Bool) a = TV(b->CreateZExt(a.v, i32()), Ty::intT(32));
                else if (a.t.isInt() && a.t.bits < 32) a = numCast(a, Ty::intT(32, a.t.sign));
                vs.push_back(a.v);
            }
        }
        llvm::Value* r = b->CreateCall(ef.fn, vs);
        return {ef.ret.k == Ty::Void ? nullptr : r, ef.ret};
    }

    TV emitConstructor(const std::string& sname, const CallExpr* c) {
        auto& si = structInfo(sname);
        Ty st = Ty::structT(sname);
        auto init = si.methods.find("init");
        if (init != si.methods.end()) {
            auto* tmp = entryAlloca(si.llty, "new." + sname);
            b->CreateStore(llvm::Constant::getNullValue(si.llty), tmp);
            std::vector<TV> args = evalArgs(init->second, c);
            callInstance(init->second, sname, tmp, args);
            return {b->CreateLoad(si.llty, tmp), st};
        }
        std::vector<const Expression*> slots(si.fields.size(), nullptr);
        size_t pos = 0;
        for (size_t i = 0; i < c->arguments.size(); ++i) {
            std::string nm = i < c->argumentNames.size() ? c->argumentNames[i] : "";
            if (nm.empty()) {
                if (pos >= slots.size()) fail("struct `" + sname + "` has " + std::to_string(slots.size()) + " field(s)");
                slots[pos++] = c->arguments[i].get();
            } else {
                int k = si.fieldIndex(nm);
                if (k < 0) fail("struct `" + sname + "` has no field `" + nm + "`");
                slots[k] = c->arguments[i].get();
            }
        }
        llvm::Value* agg = llvm::UndefValue::get(si.llty);
        for (size_t i = 0; i < slots.size(); ++i) {
            if (!slots[i]) fail("missing field `" + si.fields[i] + "` in `" + sname + "(...)`");
            TV v = emitAs(slots[i], si.types[i], "field `" + si.fields[i] + "`");
            agg = b->CreateInsertValue(agg, v.v, {(unsigned)i});
        }
        return {agg, st};
    }

    TV callInstance(const FunctionStmt* fn, const std::string& structName, llvm::Value* thisPtr,
                    std::vector<TV> args, bool isStatic = false) {
        std::vector<Ty> argTys;
        for (auto& a : args) argTys.push_back(a.t);
        bool hasThis = !structName.empty() && !isStatic;
        FnInstance& inst = getInstance(fn, structName, hasThis, argTys);
        std::vector<llvm::Value*> vs;
        if (hasThis) vs.push_back(thisPtr);
        for (size_t i = 0; i < args.size(); ++i)
            vs.push_back(implicitConvert(args[i], inst.params[i], "argument `" + fn->parameters[i] + "`").v);
        llvm::Value* r = b->CreateCall(inst.fn, vs);
        return {inst.ret.k == Ty::Void ? nullptr : r, inst.ret};
    }

    FnInstance& getInstance(const FunctionStmt* fn, const std::string& structName, bool hasThis,
                            const std::vector<Ty>& argTys) {
        std::vector<Ty> params;
        paramTypesFor(fn, argTys, nullptr, params, true);
        std::string key = instanceKey(fn, structName, hasThis, params);
        auto it = instances.find(key);
        if (it != instances.end()) return it->second;
        if (!fn->body) fail("`" + fn->name + "` has no body");

        int savedLine = curLine;
        curLine = fn->location.line ? fn->location.line : curLine;
        Ty ret = inferReturn(fn, structName, hasThis, params, key);
        if (!ret.known())
            fail("cannot infer the return type of `" + fn->name + "`; annotate it (e.g. `-> int`)");

        std::vector<llvm::Type*> lps;
        if (hasThis) lps.push_back(ptrTy());
        for (auto& p : params) lps.push_back(llType(p));
        auto* ft = llvm::FunctionType::get(llType(ret), lps, false);

        bool isExported = exported.count(fn) && structName.empty();
        std::string sym = isExported ? fn->name : "yen." + key;
        auto* f = llvm::Function::Create(ft, isExported ? llvm::Function::ExternalLinkage
                                                        : llvm::Function::InternalLinkage, sym, mod.get());
        FnInstance& inst = instances[key];
        inst = FnInstance{f, params, ret, hasThis};

        // Emit the body in a fresh context.
        auto savedIP = b->saveIP();
        FnCtx* savedCtx = cur;
        FnCtx fc;
        fc.fn = f;
        fc.ret = ret;
        fc.structName = structName;
        fc.displayName = structName.empty() ? fn->name : structName + "." + fn->name;
        cur = &fc;
        auto* entry = llvm::BasicBlock::Create(*ctx, "entry", f);
        b->SetInsertPoint(entry);
        pushScope();
        auto argIt = f->arg_begin();
        if (hasThis) {
            argIt->setName("this");
            fc.thisPtr = &*argIt;
            ++argIt;
        }
        for (size_t i = 0; i < params.size(); ++i, ++argIt) {
            argIt->setName(fn->parameters[i]);
            defineLocal(fn->parameters[i], TV(&*argIt, params[i]), true);
        }
        emitStmt(fn->body.get());
        if (!terminated()) {
            popScope();
            finishFunctionBody(fn);
        } else {
            cur->scopes.pop_back();
        }
        cur = savedCtx;
        b->restoreIP(savedIP);
        curLine = savedLine;
        return inst;
    }

    void finishFunctionBody(const FunctionStmt* fn) {
        if (terminated()) return;
        if (cur->ret.k == Ty::Void) {
            b->CreateRetVoid();
            return;
        }
        llvm::BasicBlock* bb = b->GetInsertBlock();
        if (bb != &cur->fn->getEntryBlock() && llvm::pred_empty(bb)) {
            b->CreateUnreachable();
            return;
        }
        emitPanic(strConst("function `" + fn->name + "` reached its end without returning a value"));
    }

    // ======================================================================
    // BUILTINS
    // ======================================================================
    llvm::Value* mathCall(llvm::Intrinsic::ID id, llvm::Value* x) {
        auto* f = llvm::Intrinsic::getDeclaration(mod.get(), id, {x->getType()});
        return b->CreateCall(f, {x});
    }

    TV asF64(const TV& v, const std::string& fname) {
        if (!v.t.isNum()) fail("`" + fname + "` needs a number, found `" + v.t.str() + "`");
        return numCast(v, Ty::floatT());
    }

    bool emitBuiltin(const std::string& rawName, std::vector<TV>& a, TV& out) {
        std::string name = rawName;
        auto need = [&](size_t n) {
            if (a.size() != n) fail("`" + rawName + "` takes " + std::to_string(n) + " argument(s), got " +
                                    std::to_string(a.size()));
        };
        auto needStr = [&](size_t i) {
            if (a[i].t.k != Ty::Str) fail("argument " + std::to_string(i + 1) + " of `" + rawName +
                                          "` must be a string, found `" + a[i].t.str() + "`");
        };
        // Native-library aliases.
        static const std::map<std::string, std::string> alias = {
            {"math_sqrt", "sqrt"}, {"math_sin", "sin"}, {"math_cos", "cos"}, {"math_tan", "tan"},
            {"math_pow", "pow"}, {"math_abs", "abs"}, {"math_exp", "exp"}, {"math_log", "log"},
            {"math_random", "random"}, {"math_atan2", "atan2"}, {"math_hypot", "hypot"},
            {"str_length", "len"}, {"list_length", "len"}, {"core_to_string", "str"},
            {"core_to_int", "int"}, {"core_to_float", "float"}, {"list_push", "push"},
            {"list_pop", "pop"}, {"list_sort", "sort"}, {"list_reverse", "reverse"},
            {"str_split", "split"}, {"str_join", "join"}, {"str_substring", "substring"},
            {"str_trim", "trim"}, {"str_contains", "contains"}, {"str_upper", "upper"},
            {"str_lower", "lower"}, {"str_replace", "replace"}, {"time_now", "time"},
            {"time_sleep", "sleep"}, {"math_min", "min"}, {"math_max", "max"}, {"math_log10", "log10"},
            {"math_clamp", "clamp"}, {"math_sign", "sign"}, {"math_asin", "asin"}, {"math_acos", "acos"},
            {"math_atan", "atan"}, {"str_starts_with", "starts_with"}, {"str_ends_with", "ends_with"},
            {"str_index_of", "find"}, {"str_repeat", "repeat"}, {"str_is_empty", "is_empty"},
            {"str_char_at", "char_at"}, {"list_contains", "contains"}, {"list_slice", "slice"},
            {"list_sum", "sum"},
        };
        auto al = alias.find(name);
        if (al != alias.end()) name = al->second;

        if (name == "math_floor" || name == "math_ceil" || name == "math_round") {
            need(1);
            auto id = name == "math_floor" ? llvm::Intrinsic::floor
                      : name == "math_ceil" ? llvm::Intrinsic::ceil : llvm::Intrinsic::round;
            out = {mathCall(id, asF64(a[0], rawName).v), Ty::floatT()};
            return true;
        }
        if (name == "len") {
            need(1);
            if (a[0].t.k == Ty::Array) { out = {arrLen(a[0].v), Ty::intT()}; return true; }
            if (a[0].t.k == Ty::Str) { out = {call("yen_str_len", i64(), {ptrTy()}, {a[0].v}), Ty::intT()}; return true; }
            fail("`len` needs an array or a string, found `" + a[0].t.str() + "`");
        }
        if (name == "str") { need(1); out = {toStr(a[0]), Ty::strT()}; return true; }
        if (name == "int") { need(1); out = castValue(a[0], Ty::intT()); return true; }
        if (name == "float") { need(1); out = castValue(a[0], Ty::floatT()); return true; }
        if (name == "abs") {
            need(1);
            if (a[0].t.isFloat()) { out = {mathCall(llvm::Intrinsic::fabs, a[0].v), a[0].t}; return true; }
            if (a[0].t.isInt()) {
                if (!a[0].t.sign) { out = a[0]; return true; }
                auto* f = llvm::Intrinsic::getDeclaration(mod.get(), llvm::Intrinsic::abs, {a[0].v->getType()});
                out = {b->CreateCall(f, {a[0].v, b->getFalse()}), a[0].t};
                return true;
            }
            fail("`abs` needs a number");
        }
        if (name == "min" || name == "max") {
            need(2);
            Ty t = unifyNumeric(a[0].t, a[1].t, false, false, true);
            TV x = numCast(a[0], t), y = numCast(a[1], t);
            llvm::Value* lt = emitCompare(BinaryOp::Less, x, y, nullptr, nullptr);
            out = {name == "min" ? b->CreateSelect(lt, x.v, y.v) : b->CreateSelect(lt, y.v, x.v), t};
            return true;
        }
        static const std::map<std::string, llvm::Intrinsic::ID> unaryMath = {
            {"sqrt", llvm::Intrinsic::sqrt}, {"sin", llvm::Intrinsic::sin}, {"cos", llvm::Intrinsic::cos},
            {"exp", llvm::Intrinsic::exp}, {"log", llvm::Intrinsic::log}, {"log2", llvm::Intrinsic::log2},
            {"log10", llvm::Intrinsic::log10},
        };
        auto um = unaryMath.find(name);
        if (um != unaryMath.end()) {
            need(1);
            out = {mathCall(um->second, asF64(a[0], rawName).v), Ty::floatT()};
            return true;
        }
        if (name == "tan" || name == "asin" || name == "acos" || name == "atan") {
            need(1);
            out = {call(name, f64(), {f64()}, {asF64(a[0], rawName).v}), Ty::floatT()};
            return true;
        }
        if (name == "clamp") {
            need(3);
            std::vector<TV> lo{a[0], a[1]};
            TV t1;
            emitBuiltin("max", lo, t1);
            std::vector<TV> hi{t1, a[2]};
            emitBuiltin("min", hi, out);
            return true;
        }
        if (name == "sign") {
            need(1);
            if (!a[0].t.isNum()) fail("`sign` needs a number");
            TV zero = a[0].t.isFloat() ? TV(llvm::ConstantFP::get(llType(a[0].t), 0.0), a[0].t)
                                       : TV(llvm::ConstantInt::get(llType(a[0].t), 0), a[0].t);
            llvm::Value* gt = emitCompare(BinaryOp::Greater, a[0], zero, nullptr, nullptr);
            llvm::Value* lt = emitCompare(BinaryOp::Less, a[0], zero, nullptr, nullptr);
            out = {b->CreateSub(b->CreateZExt(gt, i64()), b->CreateZExt(lt, i64())), Ty::intT()};
            return true;
        }
        if (name == "assert_eq" || name == "assert_ne") {
            need(2);
            llvm::Value* eq = emitEq(a[0], a[1], nullptr, nullptr);
            llvm::Value* bad = name == "assert_eq" ? b->CreateNot(eq) : eq;
            auto* badBB = llvm::BasicBlock::Create(*ctx, "assert.fail", cur->fn);
            auto* okBB = llvm::BasicBlock::Create(*ctx, "assert.ok", cur->fn);
            b->CreateCondBr(bad, badBB, okBB);
            b->SetInsertPoint(badBB);
            std::string op = name == "assert_eq" ? " == " : " != ";
            llvm::Value* msg = concat(strConst("assertion failed: left" + op + "right (left: "), toStr(a[0]));
            msg = concat(concat(msg, strConst(", right: ")), concat(toStr(a[1]), strConst(")")));
            emitPanic(msg);
            b->SetInsertPoint(okBB);
            out = {nullptr, Ty::voidT()};
            return true;
        }
        if (name == "sum") {
            need(1);
            if (a[0].t.k != Ty::Array || !a[0].t.elem->isNum()) fail("`sum` needs a numeric array");
            const Ty& et = *a[0].t.elem;
            auto* acc = entryAlloca(llType(et), "sum");
            b->CreateStore(llvm::Constant::getNullValue(llType(et)), acc);
            forEachElement(a[0], [&](llvm::Value*, const TV& el) {
                llvm::Value* c = b->CreateLoad(llType(et), acc);
                b->CreateStore(et.isFloat() ? b->CreateFAdd(c, el.v) : b->CreateAdd(c, el.v), acc);
            });
            out = {b->CreateLoad(llType(et), acc), et};
            return true;
        }
        if (name == "atan2" || name == "hypot") {
            need(2);
            out = {call(name, f64(), {f64(), f64()}, {asF64(a[0], rawName).v, asF64(a[1], rawName).v}), Ty::floatT()};
            return true;
        }
        if (name == "pow") {
            need(2);
            out = binaryValues(BinaryOp::Pow, asF64(a[0], rawName), asF64(a[1], rawName), nullptr, nullptr);
            return true;
        }
        if (name == "floor" || name == "ceil" || name == "round") {
            need(1);
            if (a[0].t.isInt()) { out = numCast(a[0], Ty::intT()); return true; }
            auto id = name == "floor" ? llvm::Intrinsic::floor
                      : name == "ceil" ? llvm::Intrinsic::ceil : llvm::Intrinsic::round;
            out = numCast(TV(mathCall(id, asF64(a[0], rawName).v), Ty::floatT()), Ty::intT());
            return true;
        }
        if (name == "time") { need(0); out = {call("yen_time_ms", f64(), {}, {}), Ty::floatT()}; return true; }
        if (name == "clock") { need(0); out = {call("yen_clock", f64(), {}, {}), Ty::floatT()}; return true; }
        if (name == "random") { need(0); out = {call("yen_random", f64(), {}, {}), Ty::floatT()}; return true; }
        if (name == "sleep") {
            need(1);
            if (!a[0].t.isNum()) fail("`sleep` needs milliseconds");
            llvm::Value* us = b->CreateMul(numCast(a[0], Ty::intT(32)).v, b->getInt32(1000));
            call("usleep", i32(), {i32()}, {us});
            out = {nullptr, Ty::voidT()};
            return true;
        }
        if (name == "exit") {
            need(1);
            if (!a[0].t.isInt()) fail("`exit` needs an integer code");
            auto* f = rt("exit", llvm::Type::getVoidTy(*ctx), {i32()});
            f->setDoesNotReturn();
            b->CreateCall(f, {numCast(a[0], Ty::intT(32)).v});
            out = {nullptr, Ty::voidT()};
            return true;
        }
        if (name == "panic") {
            need(1);
            emitPanic(toStr(a[0]));
            startDeadBlock();
            out = {nullptr, Ty::voidT()};
            return true;
        }
        if (name == "input") {
            llvm::Value* prompt = a.empty() ? strConst("") : toStr(a[0]);
            out = {call("yen_read_line", ptrTy(), {ptrTy()}, {prompt}), Ty::strT()};
            return true;
        }
        if (name == "io_read_file") {
            need(1); needStr(0);
            out = {call("yen_read_file", ptrTy(), {ptrTy()}, {a[0].v}), Ty::strT()};
            return true;
        }
        if (name == "io_write_file" || name == "io_append_file") {
            need(2); needStr(0);
            llvm::Value* app = llvm::ConstantInt::get(i8(), name == "io_append_file");
            out = {fromI8(call("yen_write_file", i8(), {ptrTy(), ptrTy(), i8()}, {a[0].v, toStr(a[1]), app})),
                   Ty::boolT()};
            return true;
        }
        // Collection / string functions map onto the method implementations.
        static const std::set<std::string> asMethod = {"push", "pop", "sort", "reverse", "contains", "split",
                                                       "join", "substring", "trim", "upper", "lower", "replace",
                                                       "starts_with", "ends_with", "find", "repeat", "is_empty",
                                                       "char_at", "slice"};
        if (asMethod.count(name)) {
            if (a.empty()) fail("`" + rawName + "` needs arguments");
            TV self = a[0];
            std::vector<TV> rest(a.begin() + 1, a.end());
            out = builtinMethod(self, name, rest, nullptr);
            return true;
        }
        return false;
    }

    TV builtinMethod(const TV& o, const std::string& m, std::vector<TV> args, const CallExpr* c) {
        (void)c;
        auto need = [&](size_t n) {
            if (args.size() != n) fail("`." + m + "()` takes " + std::to_string(n) + " argument(s)");
        };
        if (o.t.k == Ty::Array) {
            const Ty& et = *o.t.elem;
            if (m == "len" || m == "length") { need(0); return {arrLen(o.v), Ty::intT()}; }
            if (m == "is_empty") { need(0); return {b->CreateICmpEQ(arrLen(o.v), ci64(0)), Ty::boolT()}; }
            if (m == "push") {
                if (args.empty()) fail("`push` needs a value");
                for (auto& v : args) arrPush(o, v);
                return o;
            }
            if (m == "pop") {
                need(0);
                llvm::Value* slot = call("yen_array_pop_slot", ptrTy(), {ptrTy(), i64(), i64()},
                                         {o.v, ci64(sizeOf(et)), lineConst()});
                return {b->CreateLoad(llType(et), slot), et};
            }
            if (m == "first" || m == "last") {
                need(0);
                llvm::Value* idx = m == "first" ? (llvm::Value*)ci64(0) : b->CreateSub(arrLen(o.v), ci64(1));
                return {b->CreateLoad(llType(et), elemPtr(o, idx)), et};
            }
            if (m == "contains") { need(1); return {emitContains(o, args[0]), Ty::boolT()}; }
            if (m == "reverse") {
                need(0);
                call("yen_array_reverse", llvm::Type::getVoidTy(*ctx), {ptrTy(), i64()}, {o.v, ci64(sizeOf(et))});
                return o;
            }
            if (m == "sort") {
                need(0);
                std::string fn;
                if (et.isInt() && et.bits == 64 && et.sign) fn = "yen_array_sort_i64";
                else if (et.isFloat() && et.bits == 64) fn = "yen_array_sort_f64";
                else if (et.k == Ty::Str) fn = "yen_array_sort_str";
                else fail("`sort` supports [int], [float] and [string] arrays in yenc");
                call(fn, llvm::Type::getVoidTy(*ctx), {ptrTy()}, {o.v});
                return o;
            }
            if (m == "join") {
                if (et.k != Ty::Str) fail("`join` needs a [string] array");
                llvm::Value* sep = args.empty() ? strConst("") : toStr(args[0]);
                return {call("yen_str_join", ptrTy(), {ptrTy(), ptrTy()}, {o.v, sep}), Ty::strT()};
            }
            if (m == "slice") {
                if (args.empty() || args.size() > 2) fail("`slice` takes 1 or 2 arguments");
                for (auto& x : args) if (!x.t.isInt()) fail("`slice` bounds must be integers");
                llvm::Value* st = intCast(args[0].v, args[0].t, Ty::intT());
                llvm::Value* en = args.size() == 2 ? intCast(args[1].v, args[1].t, Ty::intT()) : (llvm::Value*)ci64(0);
                return {call("yen_array_slice", ptrTy(), {ptrTy(), i64(), i64(), i64(), i8()},
                             {o.v, ci64(sizeOf(et)), st, en, llvm::ConstantInt::get(i8(), args.size() == 2)}), o.t};
            }
            if (m == "copy") {
                need(0);
                return {call("yen_array_slice", ptrTy(), {ptrTy(), i64(), i64(), i64(), i8()},
                             {o.v, ci64(sizeOf(et)), ci64(0), ci64(0), llvm::ConstantInt::get(i8(), 0)}), o.t};
            }
            fail("no method `" + m + "` on `" + o.t.str() + "`");
        }
        if (o.t.k == Ty::Str) {
            auto strArg = [&](size_t i) -> llvm::Value* {
                if (args[i].t.k != Ty::Str) fail("`." + m + "()` needs a string argument");
                return args[i].v;
            };
            auto intArg = [&](size_t i) -> llvm::Value* {
                if (!args[i].t.isInt()) fail("`." + m + "()` needs an integer argument");
                return intCast(args[i].v, args[i].t, Ty::intT());
            };
            if (m == "len" || m == "length") { need(0); return {call("yen_str_len", i64(), {ptrTy()}, {o.v}), Ty::intT()}; }
            if (m == "is_empty") {
                need(0);
                return {b->CreateICmpEQ(call("yen_str_len", i64(), {ptrTy()}, {o.v}), ci64(0)), Ty::boolT()};
            }
            if (m == "upper") { need(0); return {call("yen_str_upper", ptrTy(), {ptrTy()}, {o.v}), Ty::strT()}; }
            if (m == "lower") { need(0); return {call("yen_str_lower", ptrTy(), {ptrTy()}, {o.v}), Ty::strT()}; }
            if (m == "trim") { need(0); return {call("yen_str_trim", ptrTy(), {ptrTy()}, {o.v}), Ty::strT()}; }
            if (m == "contains") {
                need(1);
                return {fromI8(call("yen_str_contains", i8(), {ptrTy(), ptrTy()}, {o.v, strArg(0)})), Ty::boolT()};
            }
            if (m == "starts_with" || m == "ends_with") {
                need(1);
                return {fromI8(call("yen_str_" + m, i8(), {ptrTy(), ptrTy()}, {o.v, strArg(0)})), Ty::boolT()};
            }
            if (m == "find" || m == "index_of") {
                need(1);
                return {call("yen_str_find", i64(), {ptrTy(), ptrTy()}, {o.v, strArg(0)}), Ty::intT()};
            }
            if (m == "replace") {
                need(2);
                return {call("yen_str_replace", ptrTy(), {ptrTy(), ptrTy(), ptrTy()}, {o.v, strArg(0), strArg(1)}),
                        Ty::strT()};
            }
            if (m == "repeat") {
                need(1);
                return {call("yen_str_repeat", ptrTy(), {ptrTy(), i64()}, {o.v, intArg(0)}), Ty::strT()};
            }
            if (m == "split") {
                llvm::Value* sep = args.empty() ? strConst(" ") : strArg(0);
                return {call("yen_str_split", ptrTy(), {ptrTy(), ptrTy()}, {o.v, sep}), Ty::arrayT(Ty::strT())};
            }
            if (m == "chars") {
                need(0);
                return {call("yen_str_split", ptrTy(), {ptrTy(), ptrTy()}, {o.v, strConst("")}),
                        Ty::arrayT(Ty::strT())};
            }
            if (m == "substring" || m == "slice") {
                if (args.size() < 1 || args.size() > 2) fail("`." + m + "()` takes 1 or 2 arguments");
                llvm::Value* en = args.size() == 2 ? intArg(1) : ci64(0);
                return {call("yen_str_slice", ptrTy(), {ptrTy(), i64(), i64(), i8()},
                             {o.v, intArg(0), en, llvm::ConstantInt::get(i8(), args.size() == 2)}), Ty::strT()};
            }
            if (m == "char_at") {
                need(1);
                return {call("yen_str_char_at", ptrTy(), {ptrTy(), i64(), i64()}, {o.v, intArg(0), lineConst()}),
                        Ty::strT()};
            }
            if (m == "to_int") { need(0); return castValue(o, Ty::intT()); }
            if (m == "to_float") { need(0); return castValue(o, Ty::floatT()); }
            fail("no method `" + m + "` on `string`");
        }
        if (o.t.isNum()) {
            if (m == "abs" || m == "floor" || m == "ceil" || m == "round" || m == "sqrt") {
                std::vector<TV> a{o};
                TV r;
                emitBuiltin(m, a, r);
                return r;
            }
            if (m == "to_string") return {toStr(o), Ty::strT()};
        }
        fail("no method `" + m + "` on `" + o.t.str() + "`");
    }

    // ======================================================================
    // STATEMENTS
    // ======================================================================
    void emitStmt(const Statement* s) {
        if (!s) return;
        if (s->location.line) curLine = s->location.line;
        if (terminated()) startDeadBlock();

        if (auto* p = dynamic_cast<const PrintStmt*>(s)) return emitPrint(p);
        if (auto* l = dynamic_cast<const LetStmt*>(s)) return emitLet(l->name, l->expression.get(),
                                                                      l->typeAnnotation ? &*l->typeAnnotation : nullptr,
                                                                      l->isMutable);
        if (auto* c = dynamic_cast<const ConstStmt*>(s)) return emitLet(c->name, c->expression.get(), &c->typeAnnotation, false);
        if (auto* a = dynamic_cast<const AssignStmt*>(s)) {
            VarRef r;
            if (!lookupVar(a->name, r)) fail("cannot find value `" + a->name + "` in this scope");
            if (!r.mut) fail("cannot assign twice to immutable variable `" + a->name + "` (declare it with `var`)");
            TV v = emitAs(a->expression.get(), r.t, "assignment to `" + a->name + "`");
            b->CreateStore(v.v, r.ptr);
            return;
        }
        if (auto* ca = dynamic_cast<const CompoundAssignStmt*>(s)) {
            VarRef r;
            if (!lookupVar(ca->name, r)) fail("cannot find value `" + ca->name + "` in this scope");
            if (!r.mut) fail("cannot assign twice to immutable variable `" + ca->name + "` (declare it with `var`)");
            TV curV(b->CreateLoad(llType(r.t), r.ptr), r.t);
            TV rhs = r.t.isNum() && (isIntLiteral(ca->expression.get()) || isFloatLiteral(ca->expression.get()))
                         && !(r.t.isInt() && isFloatLiteral(ca->expression.get()))
                         ? emitAs(ca->expression.get(), r.t, "compound assignment")
                         : emitExpr(ca->expression.get());
            TV res = binaryValues(ca->op, curV, rhs, nullptr, ca->expression.get());
            b->CreateStore(implicitConvert(res, r.t, "compound assignment to `" + ca->name + "`").v, r.ptr);
            return;
        }
        if (auto* inc = dynamic_cast<const IncrementStmt*>(s)) {
            VarRef r;
            if (!lookupVar(inc->name, r)) fail("cannot find value `" + inc->name + "` in this scope");
            if (!r.mut) fail("cannot assign twice to immutable variable `" + inc->name + "` (declare it with `var`)");
            llvm::Value* v = b->CreateLoad(llType(r.t), r.ptr);
            if (r.t.isInt()) {
                auto* one = llvm::ConstantInt::get(v->getType(), 1);
                v = inc->isIncrement ? b->CreateAdd(v, one) : b->CreateSub(v, one);
            } else if (r.t.isFloat()) {
                auto* one = llvm::ConstantFP::get(v->getType(), 1.0);
                v = inc->isIncrement ? b->CreateFAdd(v, one) : b->CreateFSub(v, one);
            } else {
                fail("`++`/`--` need a number, found `" + r.t.str() + "`");
            }
            b->CreateStore(v, r.ptr);
            return;
        }
        if (auto* st = dynamic_cast<const SetStmt*>(s)) {
            auto* key = dynamic_cast<const LiteralExpr*>(st->index.get());
            if (!key || !key->value.holds_alternative<std::string>()) fail("invalid field assignment");
            std::string field = key->value.get<std::string>();
            LV base = emitLValue(st->object.get());
            if (base.t.k != Ty::Struct) fail("cannot set field `" + field + "` on `" + base.t.str() + "`");
            auto& si = structInfo(base.t.name);
            int idx = si.fieldIndex(field);
            if (idx < 0) fail("struct `" + base.t.name + "` has no field `" + field + "`");
            TV v = emitAs(st->value.get(), si.types[idx], "field `" + field + "`");
            b->CreateStore(v.v, b->CreateStructGEP(si.llty, base.ptr, idx));
            return;
        }
        if (auto* ia = dynamic_cast<const IndexAssignStmt*>(s)) {
            TV o = emitExpr(ia->listExpr.get());
            if (o.t.k == Ty::Str) fail("strings are immutable; build a new string instead");
            if (o.t.k != Ty::Array) fail("cannot index-assign into `" + o.t.str() + "`");
            llvm::Value* p = elemPtr(o, indexValue(ia->indexExpr.get()));
            TV v = emitAs(ia->valueExpr.get(), *o.t.elem, "array element");
            b->CreateStore(v.v, p);
            return;
        }
        if (auto* bl = dynamic_cast<const BlockStmt*>(s)) {
            pushScope();
            for (auto& st : bl->statements) emitStmt(st.get());
            popScope();
            return;
        }
        if (auto* i = dynamic_cast<const IfStmt*>(s)) return emitIf(i);
        if (auto* w = dynamic_cast<const WhileStmt*>(s)) return emitWhile(w->condition.get(), w->body.get(), false);
        if (auto* d = dynamic_cast<const DoWhileStmt*>(s)) return emitWhile(d->condition.get(), d->body.get(), true);
        if (auto* lp = dynamic_cast<const LoopStmt*>(s)) return emitWhile(nullptr, lp->body.get(), false);
        if (auto* f = dynamic_cast<const ForStmt*>(s)) return emitFor(f);
        if (auto* rp = dynamic_cast<const RepeatStmt*>(s)) return emitRepeat(rp);
        if (dynamic_cast<const BreakStmt*>(s) || dynamic_cast<const ContinueStmt*>(s)) {
            bool isBreak = dynamic_cast<const BreakStmt*>(s) != nullptr;
            if (cur->loops.empty()) fail(std::string("`") + (isBreak ? "break" : "continue") + "` outside of a loop");
            LoopCtx& lc = cur->loops.back();
            emitDefersDownTo(lc.depth);
            b->CreateBr(isBreak ? lc.brk : lc.cont);
            startDeadBlock();
            return;
        }
        if (auto* r = dynamic_cast<const ReturnStmt*>(s)) return emitReturn(r);
        if (auto* es = dynamic_cast<const ExpressionStmt*>(s)) {
            emitExpr(es->expression.get());
            return;
        }
        if (auto* m = dynamic_cast<const MatchStmt*>(s)) return emitMatch(m);
        if (auto* sw = dynamic_cast<const SwitchStmt*>(s)) return emitSwitch(sw);
        if (auto* d = dynamic_cast<const DeferStmt*>(s)) {
            cur->scopes.back().defers.push_back(d->statement.get());
            return;
        }
        if (auto* as = dynamic_cast<const AssertStmt*>(s)) {
            llvm::Value* c = toBool(emitExpr(as->condition.get()), "assert condition");
            std::string msg = "assertion failed" + (as->message.empty() ? std::string() : ": " + as->message);
            panicIf(b->CreateNot(c), msg);
            return;
        }
        if (auto* th = dynamic_cast<const ThrowStmt*>(s)) {
            emitPanic(toStr(emitExpr(th->expression.get())));
            startDeadBlock();
            return;
        }
        if (auto* f = dynamic_cast<const FunctionStmt*>(s)) {
            // Nested function declaration: functions cannot capture, so it is global.
            if (functions.count(f->name) && functions[f->name] != f)
                fail("function `" + f->name + "` is defined more than once");
            functions[f->name] = f;
            return;
        }
        if (dynamic_cast<const TryCatchStmt*>(s))
            fail("try/catch is not supported by yenc yet; errors abort with a panic");
        if (dynamic_cast<const GoStmt*>(s)) fail("`go` is not supported by yenc yet");
        if (dynamic_cast<const StructStmt*>(s) || dynamic_cast<const EnumStmt*>(s) ||
            dynamic_cast<const ImplStmt*>(s) || dynamic_cast<const TraitStmt*>(s))
            fail("type declarations must be at the top level");
        if (dynamic_cast<const ExternBlock*>(s) || dynamic_cast<const ImportStmt*>(s)) return;
        fail("this statement is not supported by yenc yet");
    }

    void emitPrint(const PrintStmt* p) {
        TV v = emitExpr(p->expression.get());
        if (v.t.k == Ty::Void) fail("cannot print a value of type void");
        auto* printfF = rt("printf", i32(), {ptrTy()}, true);
        if (v.t.isInt()) {
            if (v.t.sign) b->CreateCall(printfF, {strConst("%lld\n"), intCast(v.v, v.t, Ty::intT())});
            else b->CreateCall(printfF, {strConst("%llu\n"), b->CreateZExt(v.v, i64())});
            return;
        }
        call("yen_print", llvm::Type::getVoidTy(*ctx), {ptrTy()}, {toStr(v)});
    }

    void emitLet(const std::string& name, const Expression* init, const std::string* ann, bool mut) {
        TV v;
        if (ann) {
            Ty t = parseType(*ann);
            v = emitAs(init, t, "declaration of `" + name + "`");
        } else {
            v = emitExpr(init);
        }
        if (v.t.k == Ty::Void) fail("cannot bind `" + name + "` to an expression with no value");
        if (cur->isMain && cur->scopes.size() == 1) {
            auto g = globals.find(name);
            if (g != globals.end()) {
                b->CreateStore(implicitConvert(v, g->second.t, "declaration of `" + name + "`").v, g->second.gv);
                return;
            }
        }
        defineLocal(name, v, mut);
    }

    void emitIf(const IfStmt* i) {
        llvm::Value* c = toBool(emitExpr(i->condition.get()), "`if` condition");
        auto* thenBB = llvm::BasicBlock::Create(*ctx, "then", cur->fn);
        auto* elseBB = i->elseBranch ? llvm::BasicBlock::Create(*ctx, "else", cur->fn) : nullptr;
        auto* endBB = llvm::BasicBlock::Create(*ctx, "endif", cur->fn);
        b->CreateCondBr(c, thenBB, elseBB ? elseBB : endBB);
        b->SetInsertPoint(thenBB);
        emitScoped(i->thenBranch.get());
        if (!terminated()) b->CreateBr(endBB);
        if (elseBB) {
            b->SetInsertPoint(elseBB);
            emitScoped(i->elseBranch.get());
            if (!terminated()) b->CreateBr(endBB);
        }
        b->SetInsertPoint(endBB);
    }

    void emitScoped(const Statement* s) {
        pushScope();
        emitStmt(s);
        popScope();
    }

    void emitWhile(const Expression* cond, const Statement* body, bool doWhile) {
        auto* condBB = llvm::BasicBlock::Create(*ctx, "loop.cond", cur->fn);
        auto* bodyBB = llvm::BasicBlock::Create(*ctx, "loop.body", cur->fn);
        auto* endBB = llvm::BasicBlock::Create(*ctx, "loop.end", cur->fn);
        b->CreateBr(doWhile ? bodyBB : condBB);
        b->SetInsertPoint(condBB);
        if (cond) b->CreateCondBr(toBool(emitExpr(cond), "loop condition"), bodyBB, endBB);
        else b->CreateBr(bodyBB);
        b->SetInsertPoint(bodyBB);
        cur->loops.push_back({endBB, condBB, cur->scopes.size()});
        emitScoped(body);
        cur->loops.pop_back();
        if (!terminated()) b->CreateBr(condBB);
        b->SetInsertPoint(endBB);
    }

    // Counted loop shared by `for i in a..b`, `range()` and `repeat`.
    void emitCountedLoop(const std::string& var, TV start, TV end, TV step, bool inclusive, const Statement* body) {
        Ty t = start.t;
        auto* idxA = entryAlloca(llType(t), var.empty() ? "rep" : var);
        b->CreateStore(start.v, idxA);
        auto* condBB = llvm::BasicBlock::Create(*ctx, "for.cond", cur->fn);
        auto* bodyBB = llvm::BasicBlock::Create(*ctx, "for.body", cur->fn);
        auto* stepBB = llvm::BasicBlock::Create(*ctx, "for.step", cur->fn);
        auto* endBB = llvm::BasicBlock::Create(*ctx, "for.end", cur->fn);
        b->CreateBr(condBB);
        b->SetInsertPoint(condBB);
        TV i(b->CreateLoad(llType(t), idxA), t);
        llvm::Value* c;
        bool negStep = false;
        if (auto* ci = llvm::dyn_cast<llvm::ConstantInt>(step.v)) negStep = t.sign && ci->isNegative();
        if (negStep) c = emitCompare(inclusive ? BinaryOp::GreaterEqual : BinaryOp::Greater, i, end, nullptr, nullptr);
        else c = emitCompare(inclusive ? BinaryOp::LessEqual : BinaryOp::Less, i, end, nullptr, nullptr);
        b->CreateCondBr(c, bodyBB, endBB);
        b->SetInsertPoint(bodyBB);
        pushScope();
        if (!var.empty()) cur->scopes.back().vars[var] = Var{idxA, t, false};
        cur->loops.push_back({endBB, stepBB, cur->scopes.size()});
        emitStmt(body);
        cur->loops.pop_back();
        popScope();
        if (!terminated()) b->CreateBr(stepBB);
        b->SetInsertPoint(stepBB);
        llvm::Value* cv = b->CreateLoad(llType(t), idxA);
        b->CreateStore(t.isFloat() ? b->CreateFAdd(cv, step.v) : b->CreateAdd(cv, step.v), idxA);
        b->CreateBr(condBB);
        b->SetInsertPoint(endBB);
    }

    void emitFor(const ForStmt* f) {
        if (auto* r = dynamic_cast<const RangeExpr*>(f->iterable.get())) {
            TV s, e;
            if (isIntLiteral(r->start.get()) && !isIntLiteral(r->end.get())) {
                e = emitExpr(r->end.get());
                s = e.t.isInt() ? emitAs(r->start.get(), e.t, "range") : emitExpr(r->start.get());
            } else {
                s = emitExpr(r->start.get());
                e = s.t.isInt() ? emitAs(r->end.get(), s.t, "range") : emitExpr(r->end.get());
            }
            if (!s.t.isInt() || !e.t.isInt()) fail("range bounds must be integers");
            Ty t = unifyNumeric(s.t, e.t, false, false, true);
            emitCountedLoop(f->var, numCast(s, t), numCast(e, t), TV(llvm::ConstantInt::get(llType(t), 1), t),
                            r->inclusive, f->body.get());
            return;
        }
        if (auto* c = dynamic_cast<const CallExpr*>(f->iterable.get())) {
            auto* v = dynamic_cast<const VariableExpr*>(c->callee.get());
            VarRef dummy;
            if (v && v->name == "range" && !functions.count("range") && !lookupVar("range", dummy)) {
                std::vector<TV> a;
                for (auto& x : c->arguments) a.push_back(emitExpr(x.get()));
                if (a.empty() || a.size() > 3) fail("`range` takes 1 to 3 arguments");
                for (auto& x : a) if (!x.t.isInt()) fail("`range` arguments must be integers");
                Ty t = a[0].t;
                for (auto& x : a) t = unifyNumeric(t, x.t, false, false, true);
                for (auto& x : a) x = numCast(x, t);
                TV one(llvm::ConstantInt::get(llType(t), 1), t);
                TV zero(llvm::ConstantInt::get(llType(t), 0), t);
                if (a.size() == 1) emitCountedLoop(f->var, zero, a[0], one, false, f->body.get());
                else emitCountedLoop(f->var, a[0], a[1], a.size() == 3 ? a[2] : one, false, f->body.get());
                return;
            }
        }
        TV coll = emitExpr(f->iterable.get());
        if (coll.t.k == Ty::Str)
            coll = TV(call("yen_str_split", ptrTy(), {ptrTy(), ptrTy()}, {coll.v, strConst("")}),
                      Ty::arrayT(Ty::strT()));
        if (coll.t.k != Ty::Array) fail("cannot iterate over a value of type `" + coll.t.str() + "`");
        const Ty& et = *coll.t.elem;
        auto* idxA = entryAlloca(i64(), "it");
        b->CreateStore(ci64(0), idxA);
        auto* condBB = llvm::BasicBlock::Create(*ctx, "forin.cond", cur->fn);
        auto* bodyBB = llvm::BasicBlock::Create(*ctx, "forin.body", cur->fn);
        auto* stepBB = llvm::BasicBlock::Create(*ctx, "forin.step", cur->fn);
        auto* endBB = llvm::BasicBlock::Create(*ctx, "forin.end", cur->fn);
        b->CreateBr(condBB);
        b->SetInsertPoint(condBB);
        llvm::Value* idx = b->CreateLoad(i64(), idxA);
        b->CreateCondBr(b->CreateICmpSLT(idx, arrLen(coll.v)), bodyBB, endBB);
        b->SetInsertPoint(bodyBB);
        pushScope();
        llvm::Value* el = b->CreateLoad(llType(et), b->CreateInBoundsGEP(llType(et), arrData(coll.v), idx));
        defineLocal(f->var, TV(el, et), false);
        cur->loops.push_back({endBB, stepBB, cur->scopes.size()});
        emitStmt(f->body.get());
        cur->loops.pop_back();
        popScope();
        if (!terminated()) b->CreateBr(stepBB);
        b->SetInsertPoint(stepBB);
        b->CreateStore(b->CreateAdd(b->CreateLoad(i64(), idxA), ci64(1)), idxA);
        b->CreateBr(condBB);
        b->SetInsertPoint(endBB);
    }

    void emitRepeat(const RepeatStmt* rp) {
        TV n = emitExpr(rp->count.get());
        if (!n.t.isInt()) fail("`repeat` needs an integer count");
        TV zero(llvm::ConstantInt::get(llType(n.t), 0), n.t);
        TV one(llvm::ConstantInt::get(llType(n.t), 1), n.t);
        emitCountedLoop(rp->varName, zero, n, one, false, rp->body.get());
    }

    void emitReturn(const ReturnStmt* r) {
        if (cur->isMain) {
            if (r->value) fail("`return` with a value at the top level");
            emitDefersDownTo(0);
            b->CreateRet(b->getInt32(0));
            startDeadBlock();
            return;
        }
        if (cur->ret.k == Ty::Void) {
            if (r->value) {
                TV v = emitExpr(r->value.get());
                if (v.t.k != Ty::Void) fail("`" + cur->displayName + "` does not return a value; remove the value or add `-> " + v.t.str() + "`");
            }
            emitDefersDownTo(0);
            b->CreateRetVoid();
        } else {
            if (!r->value) fail("`" + cur->displayName + "` must return a value of type `" + cur->ret.str() + "`");
            TV v = emitAs(r->value.get(), cur->ret, "return value");
            emitDefersDownTo(0);
            b->CreateRet(v.v);
        }
        startDeadBlock();
    }

    // ---- match / switch
    llvm::Value* literalEq(const TV& subj, const Value& lit) {
        if (lit.holds_alternative<int>()) {
            int64_t v = lit.get<int>();
            if (subj.t.isInt()) return b->CreateICmpEQ(subj.v, llvm::ConstantInt::get(llType(subj.t), (uint64_t)v, subj.t.sign));
            if (subj.t.isFloat()) return b->CreateFCmpOEQ(subj.v, llvm::ConstantFP::get(llType(subj.t), (double)v));
            if (subj.t.k == Ty::Enum) return b->CreateICmpEQ(subj.v, ci64(v));
        } else if (lit.holds_alternative<double>()) {
            if (subj.t.isNum()) {
                TV f = numCast(subj, Ty::floatT());
                return b->CreateFCmpOEQ(f.v, llvm::ConstantFP::get(f64(), lit.get<double>()));
            }
        } else if (lit.holds_alternative<bool>()) {
            if (subj.t.k == Ty::Bool) return b->CreateICmpEQ(subj.v, b->getInt1(lit.get<bool>()));
        } else if (lit.holds_alternative<std::string>()) {
            if (subj.t.k == Ty::Str)
                return emitEq(subj, TV(strConst(lit.get<std::string>()), Ty::strT()), nullptr, nullptr);
        }
        fail("pattern type does not match the matched value of type `" + subj.t.str() + "`");
    }

    llvm::Value* patternTest(const Pattern* p, const TV& subj) {
        if (dynamic_cast<const WildcardPattern*>(p) || dynamic_cast<const VariablePattern*>(p)) return b->getTrue();
        if (auto* l = dynamic_cast<const LiteralPattern*>(p)) return literalEq(subj, l->value);
        if (auto* r = dynamic_cast<const RangePattern*>(p)) {
            if (!subj.t.isNum()) fail("range patterns need a numeric value");
            auto bound = [&](const Value& v) -> TV {
                double d = v.holds_alternative<int>() ? v.get<int>() : v.get<double>();
                if (subj.t.isInt()) return TV(llvm::ConstantInt::get(llType(subj.t), (uint64_t)(int64_t)d, subj.t.sign), subj.t);
                return TV(llvm::ConstantFP::get(llType(subj.t), d), subj.t);
            };
            llvm::Value* lo = emitCompare(BinaryOp::GreaterEqual, subj, bound(r->start), nullptr, nullptr);
            llvm::Value* hi = emitCompare(r->inclusive ? BinaryOp::LessEqual : BinaryOp::Less, subj, bound(r->end),
                                          nullptr, nullptr);
            return b->CreateAnd(lo, hi);
        }
        if (auto* o = dynamic_cast<const OrPattern*>(p)) {
            llvm::Value* acc = b->getFalse();
            for (auto& alt : o->patterns) acc = b->CreateOr(acc, patternTest(alt.get(), subj));
            return acc;
        }
        fail("this pattern kind is not supported by yenc yet");
    }

    void bindPattern(const Pattern* p, const TV& subj) {
        if (auto* v = dynamic_cast<const VariablePattern*>(p)) defineLocal(v->name, subj, false);
        else if (auto* g = dynamic_cast<const GuardedPattern*>(p)) bindPattern(g->pattern.get(), subj);
    }

    void emitMatch(const MatchStmt* m) {
        TV subj = emitExpr(m->expr.get());
        auto* endBB = llvm::BasicBlock::Create(*ctx, "match.end", cur->fn);
        for (auto& arm : m->arms) {
            auto* bodyBB = llvm::BasicBlock::Create(*ctx, "arm.body", cur->fn);
            auto* nextBB = llvm::BasicBlock::Create(*ctx, "arm.next", cur->fn);
            pushScope();
            bindPattern(arm.pattern.get(), subj);
            const Pattern* p = arm.pattern.get();
            if (auto* g = dynamic_cast<const GuardedPattern*>(p)) {
                auto* guardBB = llvm::BasicBlock::Create(*ctx, "arm.guard", cur->fn);
                b->CreateCondBr(patternTest(g->pattern.get(), subj), guardBB, nextBB);
                b->SetInsertPoint(guardBB);
                b->CreateCondBr(toBool(emitExpr(g->guard.get()), "match guard"), bodyBB, nextBB);
            } else {
                b->CreateCondBr(patternTest(p, subj), bodyBB, nextBB);
            }
            b->SetInsertPoint(bodyBB);
            emitStmt(arm.body.get());
            popScope();
            if (!terminated()) b->CreateBr(endBB);
            b->SetInsertPoint(nextBB);
        }
        b->CreateBr(endBB);
        b->SetInsertPoint(endBB);
    }

    void emitSwitch(const SwitchStmt* sw) {
        TV subj = emitExpr(sw->expr.get());
        auto* endBB = llvm::BasicBlock::Create(*ctx, "switch.end", cur->fn);
        for (auto& [val, body] : sw->cases) {
            auto* bodyBB = llvm::BasicBlock::Create(*ctx, "case.body", cur->fn);
            auto* nextBB = llvm::BasicBlock::Create(*ctx, "case.next", cur->fn);
            TV cv = subj.t.isNum() && isIntLiteral(val.get()) ? emitAs(val.get(), subj.t, "case") : emitExpr(val.get());
            b->CreateCondBr(emitEq(subj, cv, nullptr, val.get()), bodyBB, nextBB);
            b->SetInsertPoint(bodyBB);
            emitScoped(body.get());
            if (!terminated()) b->CreateBr(endBB);
            b->SetInsertPoint(nextBB);
        }
        if (sw->defaultCase) emitScoped(sw->defaultCase.get());
        if (!terminated()) b->CreateBr(endBB);
        b->SetInsertPoint(endBB);
    }

    // ======================================================================
    // PROGRAM
    // ======================================================================
    bool generate(const std::vector<std::unique_ptr<Statement>>& program) {
        try {
            collect(program, true);
            resolveDeclarations();

            // Top-level variables become globals so functions can use them.
            Env genv;
            genv.scopes.emplace_back();
            for (const Statement* s : mainStmts) {
                curLine = s->location.line;
                std::string name;
                Ty t;
                bool mut = false;
                if (auto* l = dynamic_cast<const LetStmt*>(s)) {
                    name = l->name;
                    mut = l->isMutable;
                    t = l->typeAnnotation ? parseType(*l->typeAnnotation) : inferExpr(l->expression.get(), genv);
                } else if (auto* c = dynamic_cast<const ConstStmt*>(s)) {
                    name = c->name;
                    t = parseType(c->typeAnnotation);
                } else {
                    continue;
                }
                if (!t.known() || t.k == Ty::Void) {
                    if (auto* l = dynamic_cast<const LetStmt*>(s)) {
                        auto* li = dynamic_cast<const ListExpr*>(l->expression.get());
                        if (li && li->elements.empty())
                            fail("cannot infer the element type of `[]`; annotate it (e.g. `let " + name + ": [int] = [];`)");
                    }
                    fail("cannot infer the type of `" + name + "`; add a type annotation");
                }
                if (globals.count(name)) {
                    if (globals[name].t != t)
                        fail("top-level `" + name + "` is redeclared with a different type");
                    continue;
                }
                auto* gv = new llvm::GlobalVariable(*mod, llType(t), false, llvm::GlobalValue::InternalLinkage,
                                                    llvm::Constant::getNullValue(llType(t)), name);
                globals[name] = GlobalVar{gv, t, mut};
                globalTypes[name] = t;
                genv.scopes.back()[name] = t;
            }

            // main(): only when the file has executable top-level code, so a
            // file of declarations compiles to a linkable library object.
            bool hasMain = !mainStmts.empty();
            FnCtx mc;
            if (hasMain) {
                auto* mainTy = llvm::FunctionType::get(i32(), false);
                auto* mainF = llvm::Function::Create(mainTy, llvm::Function::ExternalLinkage, "main", mod.get());
                mc.fn = mainF;
                mc.isMain = true;
                mc.ret = Ty::intT(32);
                mc.displayName = "main";
                cur = &mc;
                b->SetInsertPoint(llvm::BasicBlock::Create(*ctx, "entry", mainF));
                pushScope();
            }

            // Eagerly compile fully annotated (and exported) functions so their
            // errors surface even when unused, and exports exist for linking.
            for (auto& [name, fn] : functions) {
                bool typed = fn->parameterTypes.size() == fn->parameters.size();
                for (auto& pt : fn->parameterTypes) if (pt.empty()) typed = false;
                if (typed && fn->body) {
                    getInstance(fn, "", false, {});
                } else if (exported.count(fn)) {
                    curLine = fn->location.line;
                    fail("exported function `" + name + "` must annotate all parameter types");
                }
            }

            if (hasMain) {
                for (const Statement* s : mainStmts) emitStmt(s);
                if (!terminated()) {
                    popScope();
                    if (!terminated()) b->CreateRet(b->getInt32(0));
                } else {
                    cur->scopes.pop_back();
                }
            }
            cur = nullptr;
        } catch (const CompileError& e) {
            report(e.what(), e.line);
            return false;
        }

        std::string err;
        llvm::raw_string_ostream os(err);
        if (llvm::verifyModule(*mod, &os)) {
            std::cerr << "yenc: internal error: generated invalid IR:\n" << os.str() << "\n";
            return false;
        }
        return true;
    }

    void report(const std::string& msg, int line) {
        std::cerr << (sourceFile.empty() ? "yenc" : sourceFile);
        if (line > 0) std::cerr << ":" << line;
        std::cerr << ": error: " << msg << "\n";
    }

    // ======================================================================
    // OPTIMIZATION & OUTPUT
    // ======================================================================
    void optimize(int level) {
        if (level <= 0) return;
        llvm::LoopAnalysisManager lam;
        llvm::FunctionAnalysisManager fam;
        llvm::CGSCCAnalysisManager cgam;
        llvm::ModuleAnalysisManager mam;
        llvm::PipelineTuningOptions pto;
        pto.LoopVectorization = level >= 2;
        pto.SLPVectorization = level >= 2;
        pto.LoopUnrolling = level >= 2;
        llvm::PassBuilder pb(tm.get(), pto);
        pb.registerModuleAnalyses(mam);
        pb.registerCGSCCAnalyses(cgam);
        pb.registerFunctionAnalyses(fam);
        pb.registerLoopAnalyses(lam);
        pb.crossRegisterProxies(lam, fam, cgam, mam);
        llvm::OptimizationLevel ol = level == 1 ? llvm::OptimizationLevel::O1
                                     : level == 2 ? llvm::OptimizationLevel::O2
                                                  : llvm::OptimizationLevel::O3;
        llvm::ModulePassManager mpm = pb.buildPerModuleDefaultPipeline(ol);
        mpm.run(*mod, mam);
    }

    bool emitObject(const std::string& path) {
        if (!tm) { std::cerr << "yenc: no target machine available\n"; return false; }
        std::error_code ec;
        llvm::raw_fd_ostream dest(path, ec, llvm::sys::fs::OF_None);
        if (ec) { std::cerr << "yenc: cannot open " << path << ": " << ec.message() << "\n"; return false; }
        llvm::legacy::PassManager pm;
        if (tm->addPassesToEmitFile(pm, dest, nullptr, llvm::CGFT_ObjectFile)) {
            std::cerr << "yenc: the target cannot emit object files\n";
            return false;
        }
        pm.run(*mod);
        dest.flush();
        return true;
    }

    bool emitIR(const std::string& path) {
        std::error_code ec;
        llvm::raw_fd_ostream dest(path, ec, llvm::sys::fs::OF_None);
        if (ec) { std::cerr << "yenc: cannot open " << path << ": " << ec.message() << "\n"; return false; }
        mod->print(dest, nullptr);
        return true;
    }

    static std::string shellQuote(const std::string& s) {
        std::string r = "'";
        for (char c : s) {
            if (c == '\'') r += "'\\''";
            else r += c;
        }
        return r + "'";
    }

    bool emitExecutable(const std::string& path) {
        if (!mod->getFunction("main")) {
            std::cerr << "yenc: " << (sourceFile.empty() ? "program" : sourceFile)
                      << " has no top-level statements to run (use -c to build a library object)\n";
            return false;
        }
        std::string obj = path + ".yen.o";
        if (!emitObject(obj)) return false;
        std::string rtSrc = path + ".yenrt.c";
        {
            std::ofstream rf(rtSrc);
            if (!rf) { std::cerr << "yenc: cannot write runtime source\n"; return false; }
            rf << YEN_RUNTIME_SOURCE;
        }
        const char* cc = std::getenv("YENC_CC");
        std::string compiler = cc && *cc ? cc : "cc";
        std::string cmd = compiler + " -O2 -w -o " + shellQuote(path) + " " + shellQuote(obj) + " -x c " +
                          shellQuote(rtSrc) + " -x none -lm";
        for (auto& f : linkFlags) cmd += " " + f;
        int rc = std::system(cmd.c_str());
        std::remove(obj.c_str());
        std::remove(rtSrc.c_str());
        if (rc != 0) {
            std::cerr << "yenc: linking failed (" << cmd << ")\n";
            return false;
        }
        return true;
    }
};

// ============================================================================
// PUBLIC FACADE
// ============================================================================

LLVMCodeGen::LLVMCodeGen(const std::string& moduleName, TypeChecker* tc)
    : impl(std::make_unique<CodeGenImpl>(moduleName)) {
    (void)tc;
}

LLVMCodeGen::~LLVMCodeGen() = default;

bool LLVMCodeGen::generate(const std::vector<std::unique_ptr<Statement>>& statements) {
    return impl->generate(statements);
}

bool LLVMCodeGen::emitLLVMIR(const std::string& filename) { return impl->emitIR(filename); }
bool LLVMCodeGen::emitObjectFile(const std::string& filename) { return impl->emitObject(filename); }
bool LLVMCodeGen::emitExecutable(const std::string& filename) { return impl->emitExecutable(filename); }
void LLVMCodeGen::optimize(int level) { impl->optimize(level); }
void LLVMCodeGen::printModule() { impl->mod->print(llvm::outs(), nullptr); }

bool LLVMCodeGen::verifyModule() {
    std::string err;
    llvm::raw_string_ostream os(err);
    if (llvm::verifyModule(*impl->mod, &os)) {
        std::cerr << "yenc: module verification failed:\n" << os.str() << "\n";
        return false;
    }
    return true;
}

void LLVMCodeGen::setSourceFile(const std::string& filename) {
    impl->sourceFile = filename;
    size_t slash = filename.find_last_of("/\\");
    impl->sourceDir = slash == std::string::npos ? "." : filename.substr(0, slash);
}

void LLVMCodeGen::setDebugInfo(bool enable) { impl->debugInfo = enable; }
void LLVMCodeGen::addLinkFlag(const std::string& flag) { impl->linkFlags.push_back(flag); }

void LLVMCodeGen::setNativeCPU(bool enable) {
    impl->nativeCPU = enable;
    impl->createTargetMachine();
}

} // namespace yen

#endif // HAVE_LLVM
