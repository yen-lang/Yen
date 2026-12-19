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

#include <algorithm>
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

struct ClosureInfo;

struct Ty {
    enum K { Unknown, Void, Bool, Int, Float, Str, Struct, Array, Enum, Option, Result, Map, Closure, FnRef, Class, Tuple, Chan, Ptr, Atomic, Mutex, Dyn, Set, Func };
    K k = Unknown;
    int bits = 64;
    bool sign = true;
    std::string name;                   // Struct / Enum name
    std::shared_ptr<Ty> elem;           // Array / Option / Map value / Result ok type
    std::shared_ptr<Ty> err;            // Result error type
    std::shared_ptr<ClosureInfo> clo;   // Closure: lambda + captured variable types
    const FunctionStmt* fn = nullptr;   // FnRef: a named function used as a value
    std::vector<Ty> elems;              // Tuple element types

    static Ty unknown() { return Ty(); }
    static Ty voidT() { Ty t; t.k = Void; return t; }
    static Ty boolT() { Ty t; t.k = Bool; return t; }
    static Ty intT(int bits = 64, bool sign = true) { Ty t; t.k = Int; t.bits = bits; t.sign = sign; return t; }
    static Ty floatT(int bits = 64) { Ty t; t.k = Float; t.bits = bits; return t; }
    static Ty strT() { Ty t; t.k = Str; return t; }
    static Ty structT(const std::string& n) { Ty t; t.k = Struct; t.name = n; return t; }
    static Ty enumT(const std::string& n) { Ty t; t.k = Enum; t.name = n; return t; }
    static Ty arrayT(const Ty& e) { Ty t; t.k = Array; t.elem = std::make_shared<Ty>(e); return t; }
    static Ty optionT(const Ty& e) { Ty t; t.k = Option; t.elem = std::make_shared<Ty>(e); return t; }
    static Ty resultT(const Ty& ok, const Ty& er) {
        Ty t; t.k = Result; t.elem = std::make_shared<Ty>(ok); t.err = std::make_shared<Ty>(er); return t;
    }
    static Ty mapT(const Ty& v) { Ty t; t.k = Map; t.elem = std::make_shared<Ty>(v); return t; }
    static Ty fnRefT(const FunctionStmt* f) { Ty t; t.k = FnRef; t.fn = f; return t; }
    static Ty classT(const std::string& n) { Ty t; t.k = Class; t.name = n; return t; }
    static Ty tupleT(std::vector<Ty> es) { Ty t; t.k = Tuple; t.elems = std::move(es); return t; }
    static Ty chanT(const Ty& e) { Ty t; t.k = Chan; t.elem = std::make_shared<Ty>(e); return t; }
    static Ty ptrT() { Ty t; t.k = Ptr; return t; }
    static Ty atomicT() { Ty t; t.k = Atomic; return t; }
    static Ty dynT(const std::string& trait) { Ty t; t.k = Dyn; t.name = trait; return t; }
    static Ty setT(const Ty& e) { Ty t; t.k = Set; t.elem = std::make_shared<Ty>(e); return t; }
    // fn(params...) -> ret: a type-erased function value
    static Ty funcT(std::vector<Ty> params, const Ty& ret) {
        Ty t; t.k = Func; t.elems = std::move(params); t.elem = std::make_shared<Ty>(ret); return t;
    }
    static Ty mutexT() { Ty t; t.k = Mutex; return t; }

    bool known() const;
    bool isInt() const { return k == Int; }
    bool isFloat() const { return k == Float; }
    bool isNum() const { return k == Int || k == Float; }
    bool isCallable() const { return k == Closure || k == FnRef || k == Func; }

    bool operator==(const Ty& o) const;
    bool operator!=(const Ty& o) const { return !(*this == o); }
    std::string str() const;
};

// A lambda value: which lambda, and the variables it captured (by value).
struct ClosureInfo {
    const LambdaExpr* lam = nullptr;
    int id = 0;
    std::vector<std::string> names;
    std::vector<Ty> types;
};

bool Ty::known() const {
    switch (k) {
        case Unknown: return false;
        case Array: case Option: case Map: case Chan: case Set: return elem && elem->known();
        case Result: return elem && elem->known() && err && err->known();
        case Closure:
            for (auto& t : clo->types) if (!t.known()) return false;
            return true;
        case Tuple:
            for (auto& t : elems) if (!t.known()) return false;
            return true;
        case Func:
            for (auto& t : elems) if (!t.known()) return false;
            return elem && (elem->known() || elem->k == Void);
        default: return true;
    }
}

bool Ty::operator==(const Ty& o) const {
    if (k != o.k) return false;
    switch (k) {
        case Int: return bits == o.bits && sign == o.sign;
        case Float: return bits == o.bits;
        case Struct: case Enum: case Class: case Dyn: return name == o.name;
        case Array: case Option: case Map: case Chan: case Set: return elem && o.elem && *elem == *o.elem;
        case Result: return *elem == *o.elem && *err == *o.err;
        case Closure: return clo->lam == o.clo->lam && clo->types == o.clo->types;
        case FnRef: return fn == o.fn;
        case Tuple: return elems == o.elems;
        case Func: return elems == o.elems && *elem == *o.elem;
        default: return true;
    }
}

std::string Ty::str() const {
    auto sub = [](const std::shared_ptr<Ty>& t) { return t ? t->str() : std::string("?"); };
    switch (k) {
        case Unknown: return "{unknown}";
        case Void: return "void";
        case Bool: return "bool";
        case Int:
            if (bits == 64 && sign) return "int";
            return std::string(sign ? "i" : "u") + std::to_string(bits);
        case Float: return bits == 64 ? "float" : "f32";
        case Str: return "string";
        case Struct: case Enum: case Class: return name;
        case Array: return "[" + sub(elem) + "]";
        case Option: return "Option<" + sub(elem) + ">";
        case Result: return "Result<" + sub(elem) + ", " + sub(err) + ">";
        case Map: return "{string: " + sub(elem) + "}";
        case Chan: return "Chan<" + sub(elem) + ">";
        case Ptr: return "ptr";
        case Atomic: return "Atomic";
        case Dyn: return "dyn " + name;
        case Set: return "Set<" + sub(elem) + ">";
        case Func: {
            std::string r = "fn(";
            for (size_t i = 0; i < elems.size(); ++i) r += (i ? ", " : "") + elems[i].str();
            r += ")";
            if (elem && elem->k != Void) r += " -> " + elem->str();
            return r;
        }
        case Mutex: return "Mutex";
        case Closure: {
            std::string r = "closure#" + std::to_string(clo->id);
            if (!clo->types.empty()) {
                r += "[";
                for (size_t i = 0; i < clo->types.size(); ++i) r += (i ? "," : "") + clo->types[i].str();
                r += "]";
            }
            return r;
        }
        case FnRef: return "fn " + fn->name;
        case Tuple: {
            std::string r = "(";
            for (size_t i = 0; i < elems.size(); ++i) r += (i ? ", " : "") + elems[i].str();
            return r + ")";
        }
    }
    return "?";
}

// A typed value. `owned` means the value carries a reference (+1) that the
// current statement must either store somewhere or release (see "Ownership").
struct TV {
    llvm::Value* v = nullptr;
    Ty t;
    bool owned = false;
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
    bool overflowChecks = false;  // Rust-style: panic on integer overflow (debug builds)
    bool usesRegex = false;       // link the C++ regex runtime
    bool usesCurl = false;        // link libcurl (HTTP client)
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
        // Generics: a generic declaration (`struct Pair<A, B>`) is a template;
        // each use (`Pair<int, string>`) is an instantiation with its own layout.
        std::vector<std::string> typeParams;
        bool generic = false;
        std::string base;                    // instantiation: the template's name
        std::map<std::string, Ty> typeArgs;  // instantiation: A -> int, ...
        int fieldIndex(const std::string& f) const {
            for (size_t i = 0; i < fields.size(); ++i) if (fields[i] == f) return (int)i;
            return -1;
        }
    };
    struct EnumInfo {
        const EnumStmt* decl = nullptr;
        std::vector<std::string> variants;
        llvm::GlobalVariable* names = nullptr;  // [N x ptr] variant names for printing
        // Enums with data are tagged unions: { i64 tag, [K x i64] payload }.
        bool hasData = false;
        std::map<std::string, const FunctionStmt*> methods;  // impl Enum { ... }
        std::vector<std::vector<std::string>> fieldNames;
        std::vector<std::vector<Ty>> fieldTypes;
        std::vector<llvm::StructType*> variantTys;
        llvm::StructType* llty = nullptr;
        bool resolved = false;
        // Generics, as for structs: `enum Either<L, R>` is a template and
        // `Either<int, string>` an instantiation.
        std::vector<std::string> typeParams;
        bool generic = false;
        std::string base;
        std::map<std::string, Ty> typeArgs;
        int variantIndex(const std::string& v) const {
            for (size_t i = 0; i < variants.size(); ++i) if (variants[i] == v) return (int)i;
            return -1;
        }
    };
    struct ExternFn { llvm::Function* fn; std::vector<Ty> params; Ty ret; bool vararg; };
    struct FnInstance { llvm::Function* fn; std::vector<Ty> params; Ty ret; bool hasThis; bool throws = false; };

    std::map<std::string, const FunctionStmt*> functions;
    std::set<const FunctionStmt*> exported;
    std::map<std::string, StructInfo> structs;

    // Classes: reference-counted heap objects { i64 classId, ptr drop, fields... }.
    // Field types come from annotations, defaults, or the assignments in
    // `init` for the argument types of the first construction.
    struct ClassInfo {
        const ClassStmt* decl = nullptr;
        std::string name, parent;
        int id = 0;
        std::vector<std::string> fields;       // all fields, inherited first
        std::vector<Ty> types;
        std::vector<std::string> fieldOwner;   // declaring class of each field
        std::vector<bool> fieldPrivate;
        size_t ownStart = 0;
        std::map<std::string, const FunctionStmt*> methods;  // own + trait defaults
        std::set<std::string> privateMethods;
        std::map<std::string, const FunctionStmt*> getters, setters, statics;
        std::vector<std::string> children;
        llvm::StructType* llty = nullptr;
        llvm::Function* dropFn = nullptr;
        bool fixed = false, fixing = false, prepared = false;
        // Generics: `class Box<T>` is a template, `Box<int>` an instantiation.
        std::vector<std::string> typeParams;
        bool generic = false;
        std::string base;
        std::map<std::string, Ty> typeArgs;
        int fieldIndex(const std::string& f) const {
            for (size_t i = 0; i < fields.size(); ++i) if (fields[i] == f) return (int)i;
            return -1;
        }
    };
    std::map<std::string, ClassInfo> classes;
    std::vector<std::string> classOrder;  // declaration order (class ids)
    llvm::GlobalVariable* classNames = nullptr;  // placeholder until finishClassNames()

    llvm::GlobalVariable* classNamesTable() {
        if (!classNames)
            classNames = new llvm::GlobalVariable(*mod, ptrTy(), true, llvm::GlobalValue::PrivateLinkage,
                                                  llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(*ctx)),
                                                  "yen.classnames.pending");
        return classNames;
    }

    // Class names for printing, indexed by class id (instantiations print the template name).
    void finishClassNames() {
        if (!classNames) return;
        std::vector<llvm::Constant*> names;
        for (auto& n : classOrder) {
            auto& ci = classes[n];
            names.push_back(strConst(unqualified(ci.base.empty() ? n : ci.base)));
        }
        if (names.empty()) names.push_back(strConst(""));
        auto* at = llvm::ArrayType::get(ptrTy(), names.size());
        auto* table = new llvm::GlobalVariable(*mod, at, true, llvm::GlobalValue::PrivateLinkage,
                                               llvm::ConstantArray::get(at, names), "yen.classnames");
        classNames->replaceAllUsesWith(table);
        classNames->eraseFromParent();
        classNames = table;
    }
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
    std::vector<std::pair<std::string, const Expression*>> staticInits;
    std::map<const InterpolatedStringExpr*, std::vector<std::pair<std::string, std::unique_ptr<Expression>>>> interpCache;

    // ---- per-function emission context
    // owning: the variable holds a reference released when its scope ends.
    // Borrowed variables (unmodified parameters, captures, pattern bindings)
    // only look at a value someone else keeps alive.
    struct Var { llvm::Value* ptr; Ty t; bool mut; bool captured = false; bool owning = true; };
    struct Scope {
        std::unordered_map<std::string, Var> vars;
        std::vector<const Statement*> defers;
        std::vector<std::pair<llvm::Value*, Ty>> owned;  // allocas to release at scope exit
    };
    struct LoopCtx {
        llvm::BasicBlock* brk; llvm::BasicBlock* cont; size_t depth; size_t tempMark;
        std::string label = "";  // `outer: for ...`
    };
    std::string pendingLoopLabel;  // set by a labeled loop statement, taken when its loop starts
    void pushLoop(LoopCtx lc) {
        lc.label = pendingLoopLabel;
        pendingLoopLabel.clear();
        cur->loops.push_back(lc);
    }
    // A pending release: a value, or (slot) the current content of an alloca.
    struct Temp { TV v; llvm::Value* slot = nullptr; };
    struct FnCtx {
        llvm::DISubprogram* sp = nullptr;  // debug info scope (-g)
        std::vector<Temp> temps;
        size_t tempFloor = 0;  // temps below this belong to an enclosing loop body
        llvm::Function* fn = nullptr;
        Ty ret;
        std::vector<Scope> scopes;
        std::vector<LoopCtx> loops;
        std::string structName;
        llvm::Value* thisPtr = nullptr;
        bool isMain = false;
        std::string displayName;
        // Error handling (Swift-style): a throwing function returns normally
        // with the thread-local `yen_err` set; callers test it after the call.
        bool throws = false;
        struct TryCtx { llvm::BasicBlock* catchBB; size_t depth; size_t tempMark; llvm::Value* errSlot; };
        std::vector<TryCtx> tries;
    };
    FnCtx* cur = nullptr;

    // ---- inference environment
    struct Env {
        std::vector<std::unordered_map<std::string, Ty>> scopes;
        std::string structName;
        std::vector<Ty> returns;
        bool hasThis = false;
        // Class layout inference: types assigned to `this.field` in the body.
        std::map<std::string, Ty>* fieldAssigns = nullptr;
    };

    Ty thisTypeOf(const std::string& owner) {
        if (classes.count(owner)) return Ty::classT(owner);
        if (enums.count(owner) && !structs.count(owner)) return Ty::enumT(owner);
        return Ty::structT(owner);
    }

    // ======================================================================
    // CLASS LAYOUT INFERENCE
    // ======================================================================
    // Fixes the field types of `name` (and its ancestors). `initArgs` are the
    // argument types of a construction, used to type the parameters of
    // `init` so that `this.field = expr` assignments reveal field types.
    void fixClass(const std::string& name, const std::vector<Ty>* initArgs) {
        auto& ci = classes[name];
        if (ci.fixed || ci.fixing) return;
        ci.fixing = true;
        int savedLine = curLine;
        curLine = ci.decl->location.line;
        TypeParamScope tpScope(typeParamStack, ci.typeArgs);
        auto ownInit = ci.methods.find("init");
        bool hasOwnInit = ownInit != ci.methods.end() && ownInit->second->body;
        // No init anywhere: constructor arguments fill the fields in order.
        bool positional = !findMethod(name, "init").second && initArgs;
        if (!ci.parent.empty() && !hasOwnInit) {
            if (positional) {
                std::vector<Ty> prefix(initArgs->begin(),
                                       initArgs->begin() + (long)std::min(initArgs->size(), ci.ownStart));
                fixClass(ci.parent, &prefix);
            } else {
                fixClass(ci.parent, initArgs);
            }
        }

        std::map<std::string, Ty> assigns;
        if (positional)
            for (size_t i = ci.ownStart; i < initArgs->size() && i < ci.fields.size(); ++i)
                assigns[ci.fields[i]] = (*initArgs)[i];
        const ClassStmt* cl = ci.decl;
        for (size_t i = 0; i < cl->fields.size(); ++i)
            if (i < cl->fieldDefaults.size() && cl->fieldDefaults[i]) {
                Env e;
                e.scopes.emplace_back();
                assigns[cl->fields[i]] = inferExpr(cl->fieldDefaults[i].get(), e);
            }
        auto inferBody = [&](const FunctionStmt* fn, const std::vector<Ty>* args) {
            if (!fn->body) return;
            Env env;
            env.structName = name;
            env.hasThis = true;
            env.fieldAssigns = &assigns;
            env.scopes.emplace_back();
            for (size_t p = 0; p < fn->parameters.size(); ++p) {
                const std::string& ann = p < fn->parameterTypes.size() ? fn->parameterTypes[p] : "";
                Ty t = !ann.empty() ? parseType(ann) : (args && p < args->size() ? (*args)[p] : Ty::unknown());
                env.scopes.back()[fn->parameters[p]] = t;
            }
            inferStmt(fn->body.get(), env);
        };
        if (hasOwnInit) inferBody(ownInit->second, initArgs);
        if (!ci.parent.empty()) fixClass(ci.parent, nullptr);  // if `super.init` did not already
        for (auto& [mname, fn] : ci.methods)
            if (mname != "init") inferBody(fn, nullptr);

        if (!ci.parent.empty()) {
            auto& pi = classes[ci.parent];
            for (size_t i = 0; i < ci.ownStart; ++i) ci.types[i] = pi.types[i];
        }
        for (size_t i = ci.ownStart; i < ci.fields.size(); ++i) {
            if (ci.types[i].known()) continue;
            auto a = assigns.find(ci.fields[i]);
            if (a != assigns.end() && a->second.known()) { ci.types[i] = a->second; continue; }
            fail("cannot infer the type of field `" + ci.fields[i] + "` of class `" + name +
                 "`; annotate it (e.g. `let " + ci.fields[i] + ": int;`) or give it a default (`let " +
                 ci.fields[i] + " = 0;`)");
        }
        std::vector<llvm::Type*> body{i64(), ptrTy()};
        for (auto& t : ci.types) body.push_back(llType(t));
        ci.llty->setBody(body);
        ci.fixed = true;
        ci.fixing = false;
        curLine = savedLine;
    }

    ClassInfo& fixedClass(const std::string& name) {
        fixClass(name, nullptr);
        auto& ci = classes[name];
        if (!ci.fixed) fail("class `" + name + "` is used before its fields could be typed");
        return ci;
    }

    // Field type for inference, tolerating a layout still being inferred.
    Ty classFieldType(const std::string& cls, const std::string& field, Env* env) {
        auto& ci = classes[cls];
        int idx = ci.fieldIndex(field);
        if (idx < 0) return Ty::unknown();
        if (ci.types[idx].known()) return ci.types[idx];
        if (env && env->fieldAssigns) {
            auto a = env->fieldAssigns->find(field);
            if (a != env->fieldAssigns->end()) return a->second;
        }
        return Ty::unknown();
    }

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
    // DEBUG INFO (-g): DWARF subprograms, line table, local variables
    // ======================================================================
    std::unique_ptr<llvm::DIBuilder> dib;
    llvm::DICompileUnit* diCU = nullptr;
    llvm::DIFile* diFile = nullptr;

    void initDebugInfo() {
        if (!debugInfo) return;
        dib = std::make_unique<llvm::DIBuilder>(*mod);
        std::string name = sourceFile.empty() ? "program.yen" : sourceFile;
        std::string dir = ".";
        size_t slash = name.find_last_of('/');
        if (slash != std::string::npos) { dir = name.substr(0, slash); name = name.substr(slash + 1); }
        if (dir.empty() || dir[0] != '/') {
            llvm::SmallString<256> cwd;
            llvm::sys::fs::current_path(cwd);
            dir = dir == "." ? std::string(cwd) : std::string(cwd) + "/" + dir;
        }
        diFile = dib->createFile(name, dir);
        diCU = dib->createCompileUnit(llvm::dwarf::DW_LANG_C, diFile, "yenc (YEN native compiler)", false, "", 0);
        mod->addModuleFlag(llvm::Module::Warning, "Debug Info Version", llvm::DEBUG_METADATA_VERSION);
        mod->addModuleFlag(llvm::Module::Warning, "Dwarf Version", 4);
    }

    // Attaches a DWARF subprogram to `f` (current function context `fc`).
    void beginDebugFunction(FnCtx& fc, const std::string& name, int line) {
        if (!dib) return;
        auto* st = dib->createSubroutineType(dib->getOrCreateTypeArray({}));
        unsigned ln = line > 0 ? (unsigned)line : 1;
        fc.sp = dib->createFunction(diFile, name, fc.fn->getName(), diFile, ln, st, ln,
                                    llvm::DINode::FlagPrototyped, llvm::DISubprogram::SPFlagDefinition);
        fc.fn->setSubprogram(fc.sp);
        b->SetCurrentDebugLocation(llvm::DILocation::get(*ctx, ln, 0, fc.sp));
    }

    void setDebugLine(int line) {
        if (dib && cur && cur->sp && line > 0)
            b->SetCurrentDebugLocation(llvm::DILocation::get(*ctx, (unsigned)line, 0, cur->sp));
    }

    llvm::DIType* diType(const Ty& t) {
        switch (t.k) {
            case Ty::Int:
                return dib->createBasicType(t.str(), t.bits, t.sign ? llvm::dwarf::DW_ATE_signed : llvm::dwarf::DW_ATE_unsigned);
            case Ty::Float: return dib->createBasicType(t.str(), t.bits, llvm::dwarf::DW_ATE_float);
            case Ty::Bool: return dib->createBasicType("bool", 8, llvm::dwarf::DW_ATE_boolean);
            case Ty::Enum:
                if (!enums[t.name].hasData) return dib->createBasicType(t.name, 64, llvm::dwarf::DW_ATE_signed);
                return nullptr;
            case Ty::Str:
                return dib->createPointerType(dib->createBasicType("char", 8, llvm::dwarf::DW_ATE_signed_char), 64, 0,
                                              std::nullopt, "string");
            default: return nullptr;  // aggregates: not described yet
        }
    }

    void declareDebugVar(const std::string& name, llvm::Value* alloca, const Ty& t) {
        if (!dib || !cur || !cur->sp) return;
        llvm::DIType* ty = diType(t);
        if (!ty) return;
        unsigned ln = curLine > 0 ? (unsigned)curLine : 1;
        auto* var = dib->createAutoVariable(cur->sp, name, diFile, ln, ty, true);
        dib->insertDeclare(alloca, var, dib->createExpression(), llvm::DILocation::get(*ctx, ln, 0, cur->sp),
                           b->GetInsertBlock());
    }

    // Saves/restores the insertion point *and* the debug location when code is
    // generated into another function.
    struct BuilderState {
        llvm::IRBuilderBase::InsertPoint ip;
        llvm::DebugLoc loc;
    };
    BuilderState saveBuilder() {
        BuilderState st{b->saveIP(), b->getCurrentDebugLocation()};
        b->SetCurrentDebugLocation(llvm::DebugLoc());
        return st;
    }
    void restoreBuilder(const BuilderState& st) {
        b->restoreIP(st.ip);
        b->SetCurrentDebugLocation(st.loc);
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
            case Ty::Enum: {
                auto it = enums.find(t.name);
                return it != enums.end() && it->second.hasData ? (llvm::Type*)it->second.llty : (llvm::Type*)i64();
            }
            case Ty::Option: return llvm::StructType::get(*ctx, {i1(), llType(*t.elem)});
            case Ty::Result: return llvm::StructType::get(*ctx, {i1(), llType(*t.elem), llType(*t.err)});
            case Ty::Map: return ptrTy();
            case Ty::Chan: return ptrTy();
            case Ty::Ptr: case Ty::Atomic: case Ty::Mutex: case Ty::Dyn: case Ty::Set: case Ty::Func: return ptrTy();
            case Ty::Closure: {
                std::vector<llvm::Type*> caps;
                for (auto& c : t.clo->types) caps.push_back(llType(c));
                return llvm::StructType::get(*ctx, caps);
            }
            case Ty::FnRef: return llvm::StructType::get(*ctx, {});
            case Ty::Class: return ptrTy();
            case Ty::Tuple: {
                std::vector<llvm::Type*> es;
                for (auto& e : t.elems) es.push_back(llType(e));
                return llvm::StructType::get(*ctx, es);
            }
            case Ty::Struct: {
                auto& si = structInfo(t.name);
                return si.llty;
            }
            case Ty::Unknown: break;
        }
        fail("internal: cannot lower unknown type");
    }

    uint64_t sizeOf(const Ty& t) { return mod->getDataLayout().getTypeAllocSize(llType(t)); }

    size_t tupleIndex(const Ty& t, const std::string& field) {
        if (field.empty() || !std::isdigit((unsigned char)field[0]))
            fail("tuples have no field `" + field + "`; use `.0`, `.1`, ...");
        size_t i = std::stoul(field);
        if (i >= t.elems.size())
            fail("tuple index " + field + " is out of range for `" + t.str() + "`");
        return i;
    }

    StructInfo& structInfo(const std::string& name) {
        auto it = structs.find(name);
        if (it == structs.end()) fail("unknown struct `" + name + "`");
        return it->second;
    }

    // Splits "A, B" at the top-level comma (ignoring commas nested in <>, [], {}).
    static std::pair<std::string, std::string> splitTop(const std::string& s, char sep) {
        int depth = 0;
        for (size_t i = 0; i < s.size(); ++i) {
            char c = s[i];
            if (c == '<' || c == '[' || c == '{' || c == '(') depth++;
            else if (c == '>' || c == ']' || c == '}' || c == ')') depth--;
            else if (c == sep && depth == 0) {
                std::string a = s.substr(0, i), b = s.substr(i + 1);
                while (!b.empty() && b[0] == ' ') b.erase(0, 1);
                return {a, b};
            }
        }
        return {s, ""};
    }

    // ---- generics
    // Type parameters in scope while typing a generic instantiation.
    std::vector<std::map<std::string, Ty>> typeParamStack;
    struct TypeParamScope {
        std::vector<std::map<std::string, Ty>>& stack;
        bool pushed;
        // Every function instance gets its own (possibly empty) frame: only
        // the innermost frame is visible, so names never leak across calls.
        TypeParamScope(std::vector<std::map<std::string, Ty>>& st, std::map<std::string, Ty> m)
            : stack(st), pushed(true) { stack.push_back(std::move(m)); }
        ~TypeParamScope() { if (pushed) stack.pop_back(); }
    };

    // `Pair` + [int, string] -> "Pair<int, string>", laid out on first use.
    std::string instantiateStruct(const std::string& baseName, const std::vector<Ty>& args) {
        auto& g = structs[baseName];
        if (args.size() != g.typeParams.size())
            fail("`" + baseName + "` takes " + std::to_string(g.typeParams.size()) + " type argument(s), got " +
                 std::to_string(args.size()));
        std::string name = baseName + "<";
        for (size_t i = 0; i < args.size(); ++i) {
            if (!args[i].known()) fail("cannot instantiate `" + baseName + "` with an unknown type");
            name += (i ? ", " : "") + args[i].str();
        }
        name += ">";
        if (structs.count(name)) return name;
        if (!g.decl->typeBounds.empty()) {
            std::map<std::string, Ty> m;
            for (size_t i = 0; i < args.size(); ++i) m[g.typeParams[i]] = args[i];
            checkBounds(g.decl->typeBounds, m, "`" + baseName + "`");
        }
        StructInfo si;
        si.decl = g.decl;
        si.fields = g.fields;
        si.methods = g.methods;
        si.base = baseName;
        for (size_t i = 0; i < args.size(); ++i) si.typeArgs[g.typeParams[i]] = args[i];
        si.llty = llvm::StructType::create(*ctx, "struct." + name);
        auto& inst = structs[name];
        inst = std::move(si);
        TypeParamScope scope(typeParamStack, inst.typeArgs);
        std::vector<llvm::Type*> body;
        for (size_t i = 0; i < inst.fields.size(); ++i) {
            const std::string& ft = i < inst.decl->fieldTypes.size() ? inst.decl->fieldTypes[i] : "";
            if (ft.empty()) fail("generic struct `" + baseName + "`: field `" + inst.fields[i] + "` needs a type");
            Ty t = parseType(ft);
            if (t.k == Ty::Struct && t.name == name)
                fail("type `" + name + "` contains itself by value; use an array field to make it indirect");
            inst.types.push_back(t);
            body.push_back(llType(t));
        }
        inst.llty->setBody(body);
        inst.resolved = true;
        return name;
    }

    // `Either` + [int, string] -> "Either<int, string>", laid out on first use.
    std::string instantiateEnum(const std::string& baseName, const std::vector<Ty>& args) {
        auto& g = enums[baseName];
        if (args.size() != g.typeParams.size())
            fail("`" + baseName + "` takes " + std::to_string(g.typeParams.size()) + " type argument(s), got " +
                 std::to_string(args.size()));
        std::string name = baseName + "<";
        for (size_t i = 0; i < args.size(); ++i) {
            if (!args[i].known()) fail("cannot instantiate `" + baseName + "` with an unknown type");
            name += (i ? ", " : "") + args[i].str();
        }
        name += ">";
        if (enums.count(name)) return name;
        EnumInfo ei;
        ei.decl = g.decl;
        ei.variants = g.variants;
        ei.fieldNames = g.fieldNames;
        ei.hasData = g.hasData;
        ei.base = baseName;
        for (size_t i = 0; i < args.size(); ++i) ei.typeArgs[g.typeParams[i]] = args[i];
        if (ei.hasData) ei.llty = llvm::StructType::create(*ctx, "enum." + name);
        auto& inst = enums[name];
        inst = std::move(ei);
        {
            std::vector<llvm::Constant*> names;
            for (auto& v : inst.variants) names.push_back(strConst(unqualified(baseName) + "." + v));
            auto* at = llvm::ArrayType::get(ptrTy(), names.size());
            inst.names = new llvm::GlobalVariable(*mod, at, true, llvm::GlobalValue::PrivateLinkage,
                                                  llvm::ConstantArray::get(at, names), "enum." + name);
        }
        if (!inst.hasData) { inst.resolved = true; return name; }
        TypeParamScope scope(typeParamStack, inst.typeArgs);
        uint64_t maxSize = 0;
        for (size_t v = 0; v < inst.variants.size(); ++v) {
            std::vector<Ty> tys;
            std::vector<llvm::Type*> fs;
            for (size_t f = 0; f < inst.fieldNames[v].size(); ++f) {
                const auto& types = inst.decl->variantParamTypes;
                std::string ft = v < types.size() && f < types[v].size() ? types[v][f] : "";
                if (ft.empty()) fail("generic enum `" + baseName + "`: field `" + inst.fieldNames[v][f] + "` needs a type");
                Ty t = parseType(ft);
                if (t.k == Ty::Enum && t.name == name)
                    fail("type `" + name + "` contains itself by value; use an array field to make it indirect");
                tys.push_back(t);
                fs.push_back(llType(t));
            }
            inst.fieldTypes.push_back(tys);
            auto* st = llvm::StructType::get(*ctx, fs);
            inst.variantTys.push_back(st);
            maxSize = std::max<uint64_t>(maxSize, mod->getDataLayout().getTypeAllocSize(st));
        }
        inst.llty->setBody({i64(), llvm::ArrayType::get(i64(), (maxSize + 7) / 8)});
        inst.resolved = true;
        return name;
    }

    // ---- trait objects (dyn Trait): a refcounted box { rc, i64 structId, pad, struct }
    std::map<std::string, std::vector<std::string>> traitImpls;  // trait -> implementing structs
    std::map<std::string, int64_t> structIds;
    int64_t structId(const std::string& sn) {
        auto it = structIds.find(sn);
        if (it != structIds.end()) return it->second;
        int64_t id = (int64_t)structIds.size() + 1;
        structIds[sn] = id;
        return id;
    }
    bool implementsTrait(const std::string& sn, const std::string& trait) {
        auto it = traitImpls.find(trait);
        return it != traitImpls.end() && std::find(it->second.begin(), it->second.end(), sn) != it->second.end();
    }
    // The single trait two different structs both implement ("" if none or several).
    std::string commonTrait(const std::string& a, const std::string& b2) {
        std::string found;
        for (auto& [tr, impls] : traitImpls) {
            if (std::find(impls.begin(), impls.end(), a) != impls.end() &&
                std::find(impls.begin(), impls.end(), b2) != impls.end()) {
                if (!found.empty()) return "";
                found = tr;
            }
        }
        return found;
    }

    // Does a concrete type satisfy a trait bound?
    bool satisfiesTrait(const Ty& t, const std::string& trait) {
        if (t.k == Ty::Dyn) return t.name == trait;
        if (t.k == Ty::Struct) {
            if (implementsTrait(t.name, trait)) return true;
            auto it = structs.find(t.name);
            return it != structs.end() && !it->second.base.empty() && implementsTrait(it->second.base, trait);
        }
        if (t.k == Ty::Class) {
            for (std::string c = t.name; !c.empty(); c = classes[c].parent)
                if (classTraits[c].count(trait)) return true;
        }
        return false;
    }

    void checkBounds(const std::map<std::string, std::vector<std::string>>& bounds,
                     const std::map<std::string, Ty>& args, const std::string& owner) {
        for (auto& [tp, traitsNeeded] : bounds) {
            auto a = args.find(tp);
            if (a == args.end()) continue;
            for (auto& tr : traitsNeeded) {
                if (!traits.count(tr)) fail("unknown trait `" + tr + "` in the bound of `" + tp + "` (" + owner + ")");
                if (!satisfiesTrait(a->second, tr))
                    fail("`" + a->second.str() + "` does not implement trait `" + tr + "`, required by `" + tp + ": " +
                         tr + "` in " + owner);
            }
        }
    }

    TV boxDyn(const TV& v, const Ty& to) {
        auto& si = structInfo(v.t.name);
        uint64_t size = 16 + mod->getDataLayout().getTypeAllocSize(si.llty);
        llvm::Value* box = call("yen_obj_alloc", ptrTy(), {i64()}, {ci64((int64_t)size)});
        b->CreateStore(ci64(structId(v.t.name)), box);
        TV payload = take(v);
        b->CreateStore(payload.v, b->CreateGEP(i8(), box, ci64(16)));
        return own(TV(box, to));
    }

    Ty dynMethodType(const Ty& o, const std::string& m, const std::vector<Ty>& args, const CallExpr* c) {
        Ty r = Ty::unknown();
        bool any = false;
        for (auto& sn : traitImpls[o.name]) {
            auto& si = structInfo(sn);
            auto mt = si.methods.find(m);
            if (mt == si.methods.end()) continue;
            Ty t = inferInstanceReturn(mt->second, sn, true, args, c);
            if (t.k == Ty::Unknown) return Ty::unknown();
            r = any ? merge(r, t) : t;
            any = true;
        }
        return r;
    }

    // obj.method(args) on a trait object: a switch over the implementing structs.
    std::map<std::string, FnInstance> dynDispatchers;
    TV callDyn(const TV& o, const std::string& m, std::vector<TV> args) {
        const auto& impls = traitImpls[o.t.name];
        if (impls.empty()) fail("no struct implements trait `" + o.t.name + "`");
        std::vector<Ty> argTys;
        for (auto& a : args) argTys.push_back(a.t);
        Ty ret = dynMethodType(o.t, m, argTys, nullptr);
        if (ret.k == Ty::Unknown) {
            bool found = false;
            for (auto& sn : impls) found = found || structInfo(sn).methods.count(m);
            if (!found) fail("trait `" + o.t.name + "` has no method `" + m + "`");
            fail("cannot infer the return type of `" + o.t.name + "." + m + "`; annotate it in the structs");
        }
        std::string key = "dyn." + o.t.name + "." + m + "(";
        for (auto& t : argTys) key += t.str() + ",";
        key += ")";
        auto it = dynDispatchers.find(key);
        if (it == dynDispatchers.end()) {
            std::vector<llvm::Type*> lps{ptrTy()};
            for (auto& t : argTys) lps.push_back(llType(t));
            auto* ft = llvm::FunctionType::get(llType(ret), lps, false);
            bool throws = false;
            for (auto& sn : impls) {
                auto mt = structInfo(sn).methods.find(m);
                if (mt != structInfo(sn).methods.end() && throwingFns.count(mt->second)) throws = true;
            }
            FnInstance inst{nullptr, argTys, ret, true};
            inst.throws = throws;
            inst.fn = freshFn("yen." + key, ft, [&](llvm::Function* fn) {
                cur->ret = ret;
                cur->throws = throws;
                llvm::Value* self = fn->getArg(0);
                auto* bad = newBB("dyn.missing");
                auto* sw = b->CreateSwitch(b->CreateLoad(i64(), self), bad);
                for (auto& sn : impls) {
                    auto& si = structInfo(sn);
                    auto mt = si.methods.find(m);
                    if (mt == si.methods.end()) continue;
                    auto* bb = newBB("dyn." + sn);
                    sw->addCase(llvm::cast<llvm::ConstantInt>(ci64(structId(sn))), bb);
                    b->SetInsertPoint(bb);
                    std::vector<TV> as;
                    for (size_t i = 0; i < argTys.size(); ++i) as.push_back(TV(fn->getArg((unsigned)i + 1), argTys[i]));
                    TV r = callInstance(mt->second, sn, b->CreateGEP(i8(), self, ci64(16)), as);
                    if (ret.k == Ty::Void) {
                        flushTemps(0);
                        b->CreateRetVoid();
                    } else {
                        TV rv = take(implicitConvert(r, ret, "`" + m + "` result"));
                        flushTemps(0);
                        b->CreateRet(rv.v);
                    }
                }
                b->SetInsertPoint(bad);
                emitPanic(strConst("trait object has no `" + m + "` method"));
                popScope();
            });
            it = dynDispatchers.emplace(key, inst).first;
        }
        std::vector<llvm::Value*> vs{o.v};
        for (auto& a : args) vs.push_back(a.v);
        llvm::Value* r = b->CreateCall(it->second.fn, vs);
        if (it->second.throws) checkError();
        if (ret.k == Ty::Void) return {nullptr, ret};
        return own(TV(r, ret));
    }

    // `Box` + [int] -> "Box<int>": a class of its own (id, layout, methods).
    std::string instantiateClass(const std::string& baseName, const std::vector<Ty>& args) {
        auto& g = classes[baseName];
        if (args.size() != g.typeParams.size())
            fail("`" + baseName + "` takes " + std::to_string(g.typeParams.size()) + " type argument(s), got " +
                 std::to_string(args.size()));
        std::string name = baseName + "<";
        for (size_t i = 0; i < args.size(); ++i) {
            if (!args[i].known()) fail("cannot instantiate `" + baseName + "` with an unknown type");
            name += (i ? ", " : "") + args[i].str();
        }
        name += ">";
        if (classes.count(name)) return name;
        if (!g.decl->typeBounds.empty()) {
            std::map<std::string, Ty> m;
            for (size_t i = 0; i < args.size(); ++i) m[g.typeParams[i]] = args[i];
            checkBounds(g.decl->typeBounds, m, "`" + baseName + "`");
        }
        ClassInfo ci;
        ci.decl = g.decl;
        ci.name = name;
        ci.methods = g.methods;
        ci.privateMethods = g.privateMethods;
        ci.getters = g.getters;
        ci.setters = g.setters;
        ci.statics = g.statics;
        ci.base = baseName;
        ci.parent = g.parent;  // resolved (with the type arguments) by prepareClass
        for (size_t i = 0; i < args.size(); ++i) ci.typeArgs[g.typeParams[i]] = args[i];
        ci.id = (int)classOrder.size();
        classes[name] = ci;
        classOrder.push_back(name);
        for (auto& tr : classTraits[baseName]) classTraits[name].insert(tr);
        std::set<std::string> visiting;
        prepareClass(name, visiting);
        return name;
    }

    // Which instantiation `Name(args)` of a generic class builds.
    std::string classCtorName(const std::string& name, const CallExpr* c, const std::vector<Ty>& args, const Ty* hint,
                              bool forEmit) {
        auto& g = classes[name];
        if (!g.generic) return name;
        auto* v = dynamic_cast<const VariableExpr*>(c->callee.get());
        if (v && !v->typeArgs.empty()) return parseType(name + v->typeArgs).name;
        if (hint && hint->k == Ty::Class && classes.count(hint->name) && classes[hint->name].base == name) return hint->name;
        std::map<std::string, Ty> bound;
        auto init = g.methods.find("init");
        for (size_t i = 0; i < args.size(); ++i) {
            std::string nm = i < c->argumentNames.size() ? c->argumentNames[i] : "";
            std::string ann;
            if (init != g.methods.end()) {
                const FunctionStmt* f = init->second;
                size_t k = i;
                if (!nm.empty()) {
                    auto pit = std::find(f->parameters.begin(), f->parameters.end(), nm);
                    k = pit == f->parameters.end() ? f->parameters.size() : (size_t)(pit - f->parameters.begin());
                }
                if (k < f->parameterTypes.size()) ann = f->parameterTypes[k];
            } else if (i < g.decl->fieldTypes.size()) {
                ann = g.decl->fieldTypes[i];
            }
            unifyAnn(ann, args[i], g.typeParams, bound);
        }
        std::vector<Ty> targs;
        for (auto& tp : g.typeParams) {
            auto b2 = bound.find(tp);
            if (b2 == bound.end()) {
                if (!forEmit) return "";
                fail("cannot infer the type parameter `" + tp + "` of class `" + name + "`; write `" + name +
                     "<...>(...)` or annotate the variable");
            }
            targs.push_back(b2->second);
        }
        return instantiateClass(name, targs);
    }

    // The printed name of an enum: the template's name for instantiations.
    std::string enumDisplay(const std::string& name) {
        auto it = enums.find(name);
        return unqualified(it != enums.end() && !it->second.base.empty() ? it->second.base : name);
    }

    // "m::Vec2" -> "Vec2" (module prefixes are not part of printed names)
    static std::string unqualified(const std::string& n) {
        size_t p = n.rfind("::");
        return p == std::string::npos ? n : n.substr(p + 2);
    }

    // Which instantiation `Enum.Variant(args)` builds ("" if unknown and !forEmit).
    std::string enumCtorName(const std::string& en, const std::string& variant, const CallExpr* c,
                             const std::vector<Ty>& args, const Ty* hint, bool forEmit) {
        auto& g = enums[en];
        if (!g.generic) return en;
        if (hint && hint->k == Ty::Enum && enums.count(hint->name) && enums[hint->name].base == en) return hint->name;
        int idx = g.variantIndex(variant);
        std::map<std::string, Ty> bound;
        if (idx >= 0 && c) {
            const auto& names = g.fieldNames[idx];
            const auto& types = g.decl->variantParamTypes;
            for (size_t i = 0; i < args.size(); ++i) {
                std::string nm = i < c->argumentNames.size() ? c->argumentNames[i] : "";
                size_t k = i;
                if (!nm.empty()) {
                    auto it = std::find(names.begin(), names.end(), nm);
                    k = it == names.end() ? names.size() : (size_t)(it - names.begin());
                }
                if ((size_t)idx < types.size() && k < types[idx].size()) unifyAnn(types[idx][k], args[i], g.typeParams, bound);
            }
        }
        std::vector<Ty> targs;
        for (auto& tp : g.typeParams) {
            auto b2 = bound.find(tp);
            if (b2 == bound.end()) {
                if (!forEmit) return "";
                fail("cannot infer the type parameter `" + tp + "` of `" + en + "." + variant +
                     "`; annotate the variable (e.g. `let x: " + en + "<int> = ...`)");
            }
            targs.push_back(b2->second);
        }
        return instantiateEnum(en, targs);
    }

    // The enum a variant pattern refers to, given the matched value's type.
    std::string patternEnum(const std::string& written, const Ty& subj) {
        if (subj.k == Ty::Enum && enums.count(subj.name) && enums[subj.name].base == written) return subj.name;
        return written;
    }

    // Binds type parameters by matching an annotation against a concrete type.
    void unifyAnn(const std::string& annIn, const Ty& t, const std::vector<std::string>& tps,
                  std::map<std::string, Ty>& out) {
        std::string ann = annIn;
        while (!ann.empty() && ann.front() == ' ') ann.erase(0, 1);
        while (!ann.empty() && ann.back() == ' ') ann.pop_back();
        if (ann.empty() || !t.known()) return;
        if (std::find(tps.begin(), tps.end(), ann) != tps.end()) {
            if (!out.count(ann)) out[ann] = t;
            return;
        }
        auto inner = [&](size_t from, size_t trim) { return ann.substr(from, ann.size() - from - trim); };
        if (ann.front() == '[' && ann.back() == ']' && t.k == Ty::Array) return unifyAnn(inner(1, 1), *t.elem, tps, out);
        if (ann.rfind("Option<", 0) == 0 && t.k == Ty::Option) return unifyAnn(inner(7, 1), *t.elem, tps, out);
        if (ann.rfind("Result<", 0) == 0 && t.k == Ty::Result) {
            auto [a, b2] = splitTop(inner(7, 1), ',');
            unifyAnn(a, *t.elem, tps, out);
            unifyAnn(b2, *t.err, tps, out);
            return;
        }
        if (ann.front() == '{' && ann.back() == '}' && t.k == Ty::Map) {
            auto [k, v] = splitTop(inner(1, 1), ':');
            return unifyAnn(v, *t.elem, tps, out);
        }
        if (ann.front() == '(' && ann.back() == ')' && t.k == Ty::Tuple) {
            std::string rest = inner(1, 1);
            for (size_t i = 0; !rest.empty() && i < t.elems.size(); ++i) {
                auto [a, r] = splitTop(rest, ',');
                unifyAnn(a, t.elems[i], tps, out);
                rest = r;
            }
            return;
        }
        if (auto lt = ann.find('<'); lt != std::string::npos && ann.back() == '>' && t.k == Ty::Enum) {
            auto& ei = enums[t.name];
            if (ei.base != ann.substr(0, lt)) return;
            std::string rest = ann.substr(lt + 1, ann.size() - lt - 2);
            auto& g = enums[ei.base];
            for (size_t i = 0; !rest.empty() && i < g.typeParams.size(); ++i) {
                auto [a, r] = splitTop(rest, ',');
                unifyAnn(a, ei.typeArgs[g.typeParams[i]], tps, out);
                rest = r;
            }
            return;
        }
        if (auto lt = ann.find('<'); lt != std::string::npos && ann.back() == '>' && t.k == Ty::Struct) {
            auto& si = structInfo(t.name);
            if (si.base != ann.substr(0, lt)) return;
            std::string rest = ann.substr(lt + 1, ann.size() - lt - 2);
            auto& g = structs[si.base];
            for (size_t i = 0; !rest.empty() && i < g.typeParams.size(); ++i) {
                auto [a, r] = splitTop(rest, ',');
                unifyAnn(a, si.typeArgs[g.typeParams[i]], tps, out);
                rest = r;
            }
        }
    }

    // Type parameters visible in an instance of `fn` (method of `structName`).
    std::map<std::string, Ty> typeArgsFor(const FunctionStmt* fn, const std::string& structName,
                                          const std::vector<Ty>& args) {
        std::map<std::string, Ty> m;
        if (!structName.empty()) {
            auto it = structs.find(structName);
            if (it != structs.end()) m = it->second.typeArgs;
            auto ct = classes.find(structName);
            if (ct != classes.end()) m = ct->second.typeArgs;
        }
        if (fn && !fn->typeParams.empty()) {
            std::map<std::string, Ty> bound;
            for (size_t i = 0; i < args.size() && i < fn->parameterTypes.size(); ++i)
                unifyAnn(fn->parameterTypes[i], args[i], fn->typeParams, bound);
            for (auto& tp : fn->typeParams) {
                auto b2 = bound.find(tp);
                if (b2 != bound.end()) m[tp] = b2->second;
            }
        }
        return m;
    }

    static bool mentionsTypeParam(const std::string& ann, const std::vector<std::string>& tps) {
        if (tps.empty()) return false;
        std::string word;
        for (size_t i = 0; i <= ann.size(); ++i) {
            char ch = i < ann.size() ? ann[i] : ' ';
            if (std::isalnum((unsigned char)ch) || ch == '_') { word += ch; continue; }
            if (!word.empty() && std::find(tps.begin(), tps.end(), word) != tps.end()) return true;
            word.clear();
        }
        return false;
    }

    bool typeParamsBound(const FunctionStmt* fn, const std::map<std::string, Ty>& m) {
        for (auto& tp : fn->typeParams) if (!m.count(tp)) return false;
        return true;
    }

    // Which instantiation a construction `Name(args)` builds.
    std::string ctorStruct(const std::string& name, const CallExpr* c, const std::vector<Ty>& args, const Ty* hint,
                           bool forEmit) {
        auto& g = structs[name];
        if (!g.generic) return name;
        auto* v = dynamic_cast<const VariableExpr*>(c->callee.get());
        if (v && !v->typeArgs.empty()) return parseType(name + v->typeArgs).name;
        if (hint && hint->k == Ty::Struct && structs.count(hint->name) && structs[hint->name].base == name)
            return hint->name;
        std::map<std::string, Ty> bound;
        auto init = g.methods.find("init");
        for (size_t i = 0; i < args.size(); ++i) {
            std::string nm = i < c->argumentNames.size() ? c->argumentNames[i] : "";
            std::string ann;
            if (init != g.methods.end()) {
                const FunctionStmt* f = init->second;
                size_t k = i;
                if (!nm.empty()) {
                    auto pit = std::find(f->parameters.begin(), f->parameters.end(), nm);
                    k = pit == f->parameters.end() ? f->parameters.size() : (size_t)(pit - f->parameters.begin());
                }
                if (k < f->parameterTypes.size()) ann = f->parameterTypes[k];
            } else {
                size_t k = i;
                if (!nm.empty()) {
                    auto fit = std::find(g.fields.begin(), g.fields.end(), nm);
                    k = fit == g.fields.end() ? g.fields.size() : (size_t)(fit - g.fields.begin());
                }
                if (k < g.decl->fieldTypes.size()) ann = g.decl->fieldTypes[k];
            }
            unifyAnn(ann, args[i], g.typeParams, bound);
        }
        std::vector<Ty> targs;
        for (auto& tp : g.typeParams) {
            auto b2 = bound.find(tp);
            if (b2 == bound.end()) {
                if (!forEmit) return "";
                fail("cannot infer the type parameter `" + tp + "` of `" + name + "`; write `" + name + "<...>(...)` "
                     "or annotate the variable (e.g. `let s: " + name + "<int> = ...`)");
            }
            targs.push_back(b2->second);
        }
        return instantiateStruct(name, targs);
    }

    Ty parseType(const std::string& s) {
        if (s.rfind("fn(", 0) == 0) {  // fn(a, b) -> r
            int depth = 0;
            size_t close = std::string::npos;
            for (size_t i = 2; i < s.size(); ++i) {
                if (s[i] == '(' || s[i] == '[' || s[i] == '{' || s[i] == '<') depth++;
                else if (s[i] == ')' || s[i] == ']' || s[i] == '}' || s[i] == '>') {
                    if (--depth == 0 && s[i] == ')') { close = i; break; }
                }
            }
            if (close == std::string::npos) fail("bad function type `" + s + "`");
            std::vector<Ty> ps;
            std::string rest = s.substr(3, close - 3);
            while (!rest.empty()) {
                auto [a, r] = splitTop(rest, ',');
                ps.push_back(parseType(a));
                rest = r;
            }
            Ty ret = Ty::voidT();
            size_t arrow = s.find("->", close);
            if (arrow != std::string::npos) {
                std::string rt = s.substr(arrow + 2);
                while (!rt.empty() && rt[0] == ' ') rt.erase(0, 1);
                ret = parseType(rt);
            }
            return Ty::funcT(ps, ret);
        }
        if (s.size() >= 2 && s.front() == '(' && s.back() == ')') {
            std::vector<Ty> es;
            std::string rest = s.substr(1, s.size() - 2);
            while (!rest.empty()) {
                auto [a, r] = splitTop(rest, ',');
                es.push_back(parseType(a));
                rest = r;
            }
            if (es.size() < 2) fail("a tuple type needs at least two elements: `" + s + "`");
            return Ty::tupleT(es);
        }
        if (s.size() >= 2 && s.front() == '[' && s.back() == ']')
            return Ty::arrayT(parseType(s.substr(1, s.size() - 2)));
        if (s.size() >= 2 && s.front() == '{' && s.back() == '}') {
            auto [k, v] = splitTop(s.substr(1, s.size() - 2), ':');
            if (parseType(k).k != Ty::Str) fail("map keys must be strings: `" + s + "`");
            return Ty::mapT(parseType(v));
        }
        if (s.rfind("Option<", 0) == 0 && s.back() == '>')
            return Ty::optionT(parseType(s.substr(7, s.size() - 8)));
        if (s.rfind("Set<", 0) == 0 && s.back() == '>')
            return Ty::setT(parseType(s.substr(4, s.size() - 5)));
        if (s.rfind("Chan<", 0) == 0 && s.back() == '>')
            return Ty::chanT(parseType(s.substr(5, s.size() - 6)));
        if (s.rfind("Result<", 0) == 0 && s.back() == '>') {
            auto [a, b] = splitTop(s.substr(7, s.size() - 8), ',');
            if (b.empty()) fail("`Result` needs two types: `Result<T, E>`");
            return Ty::resultT(parseType(a), parseType(b));
        }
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
            {"ptr", Ty::ptrT()}, {"Atomic", Ty::atomicT()}, {"Mutex", Ty::mutexT()},
        };
        auto it = prims.find(s);
        if (it != prims.end()) return it->second;
        if (!typeParamStack.empty()) {
            auto f = typeParamStack.back().find(s);
            if (f != typeParamStack.back().end()) return f->second;
        }
        if (auto lt = s.find('<'); lt != std::string::npos && s.back() == '>') {
            std::string baseName = s.substr(0, lt);
            auto g = structs.find(baseName);
            auto ge = enums.find(baseName);
            bool isStruct = g != structs.end() && g->second.generic;
            bool isEnum = ge != enums.end() && ge->second.generic;
            bool isClass = classes.count(baseName) && classes[baseName].generic;
            if (!isStruct && !isEnum && !isClass) fail("`" + baseName + "` is not a generic type");
            std::vector<Ty> args;
            std::string rest = s.substr(lt + 1, s.size() - lt - 2);
            while (!rest.empty()) {
                auto [a, r] = splitTop(rest, ',');
                args.push_back(parseType(a));
                rest = r;
            }
            if (isEnum) return Ty::enumT(instantiateEnum(baseName, args));
            if (isClass) return Ty::classT(instantiateClass(baseName, args));
            return Ty::structT(instantiateStruct(baseName, args));
        }
        if (structs.count(s) && structs[s].generic)
            fail("generic struct `" + s + "` needs type arguments (e.g. `" + s + "<int>`)");
        if (structs.count(s)) return Ty::structT(s);
        if (s.rfind("dyn ", 0) == 0) {
            std::string tn = s.substr(4);
            if (!traits.count(tn)) fail("unknown trait `" + tn + "` in `" + s + "`");
            return Ty::dynT(tn);
        }
        if (traits.count(s) && !structs.count(s) && !classes.count(s)) return Ty::dynT(s);
        if (enums.count(s) && enums[s].generic)
            fail("generic enum `" + s + "` needs type arguments (e.g. `" + s + "<int>`)");
        if (enums.count(s)) return Ty::enumT(s);
        if (classes.count(s) && classes[s].generic)
            fail("generic class `" + s + "` needs type arguments (e.g. `" + s + "<int>`)");
        if (classes.count(s)) return Ty::classT(s);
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

    // String literals are immortal YEN strings: a header with rc = -1 followed
    // by the characters, so retain/release on them do nothing.
    std::map<std::string, llvm::Constant*> strConsts;
    llvm::Constant* strConst(const std::string& s) {
        auto it = strConsts.find(s);
        if (it != strConsts.end()) return it->second;
        auto* chars = llvm::ConstantDataArray::getString(*ctx, s, true);
        auto* st = llvm::StructType::get(*ctx, {i64(), i64(), chars->getType()});
        auto* init = llvm::ConstantStruct::get(st, {ci64(-1), ci64(0), chars});
        auto* gv = new llvm::GlobalVariable(*mod, st, true, llvm::GlobalValue::PrivateLinkage, init, ".str");
        gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
        gv->setAlignment(llvm::Align(16));
        llvm::Constant* idx[] = {b->getInt32(0), b->getInt32(2), b->getInt32(0)};
        auto* ptr = llvm::ConstantExpr::getInBoundsGetElementPtr(st, gv, idx);
        strConsts[s] = ptr;
        return ptr;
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

    // Panics with a message built in the current (panic-only) block; its
    // temporaries are dropped from bookkeeping since the program exits.
    void panicWith(const std::function<TV()>& build) {
        size_t mark = cur->temps.size();
        TV msg = build();
        if (catchable()) raise(msg);
        else emitPanic(msg.v);
        cur->temps.resize(mark);
    }

    // ======================================================================
    // ERRORS (throw / try / catch)
    //
    // `throw` stores a +1 string in the thread-local `yen_err` and jumps to
    // the innermost `catch` of the function, or returns early from a
    // throwing function (callers test `yen_err` after each call), releasing
    // temporaries and variables like `return` does. Inside a `try` block or
    // a throwing function, runtime errors (bounds, division by zero,
    // overflow, unwrap, failed conversions, missing keys) are raised the
    // same way; elsewhere they are panics.
    // ======================================================================
    llvm::GlobalVariable* errGlobal = nullptr;
    llvm::GlobalVariable* errGV() {
        if (!errGlobal) {
            errGlobal = new llvm::GlobalVariable(*mod, ptrTy(), false, llvm::GlobalValue::ExternalLinkage, nullptr,
                                                 "yen_err", nullptr, llvm::GlobalValue::GeneralDynamicTLSModel);
        }
        return errGlobal;
    }

    llvm::GlobalVariable* errLineGlobal = nullptr;
    llvm::GlobalVariable* errLineGV() {  // source line of the pending error (for uncaught panics)
        if (!errLineGlobal) {
            errLineGlobal = new llvm::GlobalVariable(*mod, i64(), false, llvm::GlobalValue::ExternalLinkage, nullptr,
                                                     "yen_err_line", nullptr, llvm::GlobalValue::GeneralDynamicTLSModel);
        }
        return errLineGlobal;
    }
    void markErrorLine() { b->CreateStore(lineConst(), errLineGV()); }

    bool catchable() const { return cur && (!cur->tries.empty() || cur->throws); }

    // The error is in `yen_err`: leave for the handler.
    void emitErrorJump() {
        auto* gv = errGV();
        llvm::Value* e = b->CreateLoad(ptrTy(), gv, "err");
        auto* null = llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(*ctx));
        if (!cur->tries.empty()) {
            FnCtx::TryCtx t = cur->tries.back();
            b->CreateStore(null, gv);
            b->CreateStore(e, t.errSlot);
            emitReleaseTempsAbove(t.tempMark);
            unwindTo(t.depth);
            if (!terminated()) b->CreateBr(t.catchBB);
        } else if (cur->throws) {
            b->CreateStore(null, gv);
            emitReleaseTempsAbove(0);
            unwindTo(0);
            if (terminated()) return;
            b->CreateStore(e, gv);
            if (cur->ret.k == Ty::Void) b->CreateRetVoid();
            else b->CreateRet(llvm::Constant::getNullValue(llType(cur->ret)));
        } else {
            unwindTo(0);  // `finally` blocks and defers still run
            if (terminated()) return;
            auto* f = rt("yen_panic", llvm::Type::getVoidTy(*ctx), {ptrTy(), i64()});
            f->setDoesNotReturn();
            b->CreateCall(f, {e, b->CreateLoad(i64(), errLineGV())});
            b->CreateUnreachable();
        }
    }

    // Raises `msg` (a string value; borrowed or owned).
    void raise(TV msg) {
        msg = take(msg);
        b->CreateStore(msg.v, errGV());
        markErrorLine();
        emitErrorJump();
    }

    // After a call that may set `yen_err`.
    void checkError() {
        if (!cur) return;
        llvm::Value* e = b->CreateLoad(ptrTy(), errGV());
        auto* errBB = newBB("raised");
        auto* okBB = newBB("noerr");
        b->CreateCondBr(b->CreateICmpNE(e, llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(*ctx))), errBB, okBB,
                        llvm::MDBuilder(*ctx).createBranchWeights(1, 1 << 20));
        b->SetInsertPoint(errBB);
        emitErrorJump();
        b->SetInsertPoint(okBB);
    }

    // ======================================================================
    // CONCURRENCY: goroutines and channels
    // ======================================================================
    // for v in ch { ... }: receives until the channel is closed and drained.
    void emitChanLoop(TV ch, const Statement* body, const std::function<void(const TV&)>& bind) {
        if (hasRC(ch.t)) ch = own(take(ch));
        const Ty& et = *ch.t.elem;
        auto* slot = entryAlloca(llType(et), "recv");
        auto* condBB = newBB("chan.recv");
        auto* bodyBB = newBB("chan.body");
        auto* endBB = newBB("chan.end");
        b->CreateBr(condBB);
        b->SetInsertPoint(condBB);
        llvm::Value* ok = fromI8(call("yen_chan_recv", i8(), {ptrTy(), ptrTy()}, {ch.v, slot}));
        b->CreateCondBr(ok, bodyBB, endBB);
        b->SetInsertPoint(bodyBB);
        pushScope();
        // The received value (+1) belongs to the iteration's scope, so it is
        // released at the end of each iteration and on break/continue; the
        // loop variables (or destructured names) borrow from it.
        TV item = own(TV(b->CreateLoad(llType(et), slot), et));
        defineLocal(" chan.item", item, false);
        bind(TV(item.v, et));
        pushLoop({endBB, condBB, cur->scopes.size() - 1, cur->temps.size()});
        emitStmt(body);
        cur->loops.pop_back();
        popScope();
        if (!terminated()) b->CreateBr(condBB);
        b->SetInsertPoint(endBB);
    }

    // select { recv(ch) as v => ...  send(ch, x) => ...  timeout(ms) => ...  default => ... }
    // Tries the arms in order; with nothing ready, runs `default` or sleeps
    // until any channel changes (or the timeout passes) and tries again.
    void emitSelect(const SelectStmt* sel) {
        struct ArmState { TV ch; llvm::Value* slot = nullptr; Ty et; };
        std::vector<ArmState> st(sel->arms.size());
        const SelectArm* def = nullptr;
        const SelectArm* tmo = nullptr;
        llvm::Value* deadline = nullptr;
        // Evaluate channels and values once, up front.
        for (size_t i = 0; i < sel->arms.size(); ++i) {
            const SelectArm& a = sel->arms[i];
            if (a.kind == SelectArm::Default) { if (def) fail("`select` has two `default` arms"); def = &a; continue; }
            if (a.kind == SelectArm::Timeout) {
                if (tmo) fail("`select` has two `timeout` arms");
                tmo = &a;
                TV ms = emitExpr(a.value.get());
                if (!ms.t.isNum()) fail("`timeout` needs milliseconds");
                deadline = b->CreateFAdd(call("yen_time_now", f64(), {}, {}), numCast(ms, Ty::floatT()).v);
                continue;
            }
            TV ch = emitExpr(a.channel.get());
            if (ch.t.k != Ty::Chan) fail("`" + std::string(a.kind == SelectArm::Recv ? "recv" : "send") +
                                         "` in select needs a channel, found `" + ch.t.str() + "`");
            if (hasRC(ch.t)) ch = own(take(ch));
            st[i].ch = ch;
            st[i].et = *ch.t.elem;
            st[i].slot = entryAlloca(llType(st[i].et), a.kind == SelectArm::Recv ? "sel.recv" : "sel.send");
            if (a.kind == SelectArm::Send) {
                TV v = take(implicitConvert(emitExpr(a.value.get(), &st[i].et), st[i].et, "channel value"));
                b->CreateStore(v.v, st[i].slot);
            }
        }
        if (def && tmo) fail("`select` cannot have both `default` and `timeout`");
        auto releaseUnsent = [&](size_t except) {
            for (size_t j = 0; j < sel->arms.size(); ++j)
                if (j != except && sel->arms[j].kind == SelectArm::Send && hasRC(st[j].et))
                    releaseValue(TV(b->CreateLoad(llType(st[j].et), st[j].slot), st[j].et));
        };
        auto* loopBB = newBB("select.try");
        auto* endBB = newBB("select.end");
        std::vector<llvm::BasicBlock*> armBBs(sel->arms.size(), nullptr);
        for (size_t i = 0; i < sel->arms.size(); ++i) armBBs[i] = newBB("select.arm");
        auto* aliveSlot = entryAlloca(i64(), "select.alive");
        b->CreateBr(loopBB);
        b->SetInsertPoint(loopBB);
        llvm::Value* epoch = call("yen_select_epoch", i64(), {}, {});
        b->CreateStore(ci64(0), aliveSlot);
        for (size_t i = 0; i < sel->arms.size(); ++i) {
            const SelectArm& a = sel->arms[i];
            if (a.kind != SelectArm::Recv && a.kind != SelectArm::Send) continue;
            llvm::Value* ok = fromI8(call(a.kind == SelectArm::Recv ? "yen_chan_try_recv" : "yen_chan_try_send", i8(),
                                          {ptrTy(), ptrTy()}, {st[i].ch.v, st[i].slot}));
            auto* nextBB = newBB("select.next");
            b->CreateCondBr(ok, armBBs[i], nextBB);
            b->SetInsertPoint(nextBB);
            llvm::Value* done = fromI8(call("yen_chan_done", i8(), {ptrTy()}, {st[i].ch.v}));
            b->CreateStore(b->CreateAdd(b->CreateLoad(i64(), aliveSlot), b->CreateZExt(b->CreateNot(done), i64())),
                           aliveSlot);
        }
        llvm::BasicBlock* defBB = def ? newBB("select.default") : nullptr;
        llvm::BasicBlock* tmoBB = tmo ? newBB("select.timeout") : nullptr;
        if (def) {
            b->CreateBr(defBB);
        } else {
            if (!tmo) panicIf(b->CreateICmpEQ(b->CreateLoad(i64(), aliveSlot), ci64(0)),
                              "select: every channel is closed and no default or timeout arm can run");
            llvm::Value* woke = fromI8(call("yen_select_wait", i8(), {i64(), f64()},
                                            {epoch, deadline ? deadline : llvm::ConstantFP::get(f64(), -1.0)}));
            if (tmo) b->CreateCondBr(woke, loopBB, tmoBB);
            else b->CreateBr(loopBB);
        }
        // Arm bodies.
        auto emitBody = [&](const SelectArm& a, size_t idx, bool isChanArm) {
            pushScope();
            releaseUnsent(isChanArm ? idx : (size_t)-1);
            if (a.kind == SelectArm::Recv) {
                TV v = own(TV(b->CreateLoad(llType(st[idx].et), st[idx].slot), st[idx].et));
                if (!a.binding.empty()) defineLocal(a.binding, v, false);
            }
            emitStmt(a.body.get());
            popScope();
            if (!terminated()) b->CreateBr(endBB);
        };
        for (size_t i = 0; i < sel->arms.size(); ++i) {
            const SelectArm& a = sel->arms[i];
            if (a.kind != SelectArm::Recv && a.kind != SelectArm::Send) { armBBs[i]->eraseFromParent(); continue; }
            b->SetInsertPoint(armBBs[i]);
            emitBody(a, i, true);
        }
        if (def) { b->SetInsertPoint(defBB); emitBody(*def, (size_t)-1, false); }
        if (tmo) { b->SetInsertPoint(tmoBB); emitBody(*tmo, (size_t)-1, false); }
        b->SetInsertPoint(endBB);
    }

    TV chanSend(const TV& ch, TV v) {
        v = take(implicitConvert(v, *ch.t.elem, "channel value"));
        auto* slot = entryAlloca(llType(*ch.t.elem), "send");
        b->CreateStore(v.v, slot);
        llvm::Value* ok = fromI8(call("yen_chan_send", i8(), {ptrTy(), ptrTy()}, {ch.v, slot}));
        panicIf(b->CreateNot(ok), "send on a closed channel");
        return {nullptr, Ty::voidT()};
    }

    TV chanRecv(const TV& ch, bool tryOnly) {
        const Ty& et = *ch.t.elem;
        auto* slot = entryAlloca(llType(et), "recv");
        llvm::Value* ok = fromI8(call(tryOnly ? "yen_chan_try_recv" : "yen_chan_recv", i8(), {ptrTy(), ptrTy()},
                                      {ch.v, slot}));
        if (!tryOnly) {
            panicIf(b->CreateNot(ok), "receive from a closed and empty channel");
            return own(TV(b->CreateLoad(llType(et), slot), et));
        }
        Ty ot = Ty::optionT(et);
        auto* someBB = newBB("recv.some");
        auto* noneBB = newBB("recv.none");
        auto* endBB = newBB("recv.end");
        b->CreateCondBr(ok, someBB, noneBB);
        b->SetInsertPoint(someBB);
        llvm::Value* sv = llvm::UndefValue::get(llType(ot));
        sv = b->CreateInsertValue(b->CreateInsertValue(sv, b->getTrue(), {0}), b->CreateLoad(llType(et), slot), {1});
        b->CreateBr(endBB);
        b->SetInsertPoint(noneBB);
        llvm::Value* nv = llvm::Constant::getNullValue(llType(ot));
        b->CreateBr(endBB);
        b->SetInsertPoint(endBB);
        auto* phi = b->CreatePHI(llType(ot), 2);
        phi->addIncoming(sv, someBB);
        phi->addIncoming(nv, noneBB);
        return own(TV(phi, ot));
    }

    // Channel operations as functions and methods. Returns false if `name`
    // is not one of them.
    bool chanBuiltin(const std::string& name, const TV& ch, std::vector<TV>& rest, TV& out) {
        if (ch.t.k != Ty::Chan) return false;
        if (name == "send") {
            if (rest.size() != 1) fail("`send` takes a channel and a value");
            out = chanSend(ch, rest[0]);
            return true;
        }
        if (name == "recv") { out = chanRecv(ch, false); return true; }
        if (name == "try_recv") { out = chanRecv(ch, true); return true; }
        if (name == "close" || name == "close_chan") {
            call("yen_chan_close", llvm::Type::getVoidTy(*ctx), {ptrTy()}, {ch.v});
            out = {nullptr, Ty::voidT()};
            return true;
        }
        if (name == "len") { out = {call("yen_chan_len", i64(), {ptrTy()}, {ch.v}), Ty::intT()}; return true; }
        return false;
    }

    Ty chanBuiltinType(const std::string& name, const Ty& ch) {
        if (name == "recv") return *ch.elem;
        if (name == "try_recv") return Ty::optionT(*ch.elem);
        if (name == "len") return Ty::intT();
        if (name == "send" || name == "close" || name == "close_chan") return Ty::voidT();
        return Ty::unknown();
    }

    // chan(cap) / chan<T>(cap): the element type comes from the type
    // argument, the expected type, or later sends.
    Ty chanCtorType(const CallExpr* c, const Ty* hint) {
        auto* v = dynamic_cast<const VariableExpr*>(c->callee.get());
        if (v && !v->typeArgs.empty()) return Ty::chanT(parseType(v->typeArgs.substr(1, v->typeArgs.size() - 2)));
        if (hint && hint->k == Ty::Chan) return *hint;
        return Ty::chanT(Ty::unknown());
    }

    TV emitChanNew(const CallExpr* c, const Ty* hint) {
        Ty t = chanCtorType(c, hint);
        if (!t.known())
            fail("cannot infer the element type of this channel; write `chan<int>(...)` or annotate it "
                 "(e.g. `let ch: Chan<int> = chan(10);`)");
        llvm::Value* cap = ci64(0);
        if (!c->arguments.empty()) {
            TV n = emitExpr(c->arguments[0].get());
            if (!n.t.isInt()) fail("channel capacity must be an integer");
            cap = intCast(n.v, n.t, Ty::intT());
        }
        const Ty& et = *t.elem;
        llvm::Value* drop = hasRC(et) ? (llvm::Value*)slotFn(et, false)
                                      : (llvm::Value*)llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(*ctx));
        return own(TV(call("yen_chan_new", ptrTy(), {i64(), i64(), ptrTy()}, {cap, ci64(sizeOf(et)), drop}), t));
    }

    // go f(args) / go closure(args): the arguments (and the closure) are
    // moved into a heap block that a new thread unpacks, calls, and frees.
    int goCounter = 0;
    void emitGo(const GoStmt* g) {
        auto* c = dynamic_cast<const CallExpr*>(g->expression.get());
        const FunctionStmt* fn = nullptr;
        TV clo;
        std::vector<TV> args;
        if (!c) {
            // go || expr / go || { ... }: run a closure (its captures move along)
            auto* lam = dynamic_cast<const LambdaExpr*>(g->expression.get());
            if (!lam) fail("`go` needs a function call or a closure, e.g. `go worker(ch);` or `go || { ... };`");
            if (!lam->parameters.empty()) fail("a closure started with `go` takes no parameters");
            clo = emitExpr(lam);
            if (clo.t.k != Ty::Closure) fail("`go` needs a function call or a closure");
        }
        auto* v = c ? dynamic_cast<const VariableExpr*>(c->callee.get()) : nullptr;
        VarRef local;
        bool isLocal = v && lookupVar(v->name, local);
        if (!c) {
        } else if (v && !isLocal && functions.count(v->name)) {
            fn = functions[v->name];
            args = evalArgs(fn, c);
        } else {
            clo = emitExpr(c->callee.get());
            if (clo.t.k == Ty::FnRef) {
                fn = clo.t.fn;
                clo = TV();
                args = evalArgs(fn, c);
            } else if (clo.t.k == Ty::Closure) {
                for (auto& a : c->arguments) args.push_back(emitExpr(a.get()));
            } else {
                fail("`go` needs a function or a closure call");
            }
        }
        // Pack: { closure?, args... } (all owned).
        std::vector<Ty> packTys;
        if (clo.v) packTys.push_back(clo.t);
        for (auto& a : args) packTys.push_back(a.t);
        std::vector<llvm::Type*> lts;
        for (auto& t : packTys) lts.push_back(llType(t));
        auto* packTy = llvm::StructType::get(*ctx, lts);
        llvm::Value* env = call("yen_alloc", ptrTy(), {i64()}, {ci64((int64_t)mod->getDataLayout().getTypeAllocSize(packTy) + 1)});
        unsigned idx = 0;
        if (clo.v) b->CreateStore(take(clo).v, b->CreateStructGEP(packTy, env, idx++));
        for (auto& a : args) b->CreateStore(take(a).v, b->CreateStructGEP(packTy, env, idx++));

        // The thread entry: void yen.go.N(ptr env)
        std::vector<Ty> argTys;
        for (auto& a : args) argTys.push_back(a.t);
        auto* tramp = llvm::Function::Create(llvm::FunctionType::get(llvm::Type::getVoidTy(*ctx), {ptrTy()}, false),
                                             llvm::Function::InternalLinkage, "yen.go." + std::to_string(goCounter++),
                                             mod.get());
        auto saved = saveBuilder();
        FnCtx* savedCtx = cur;
        FnCtx fc;
        fc.fn = tramp;
        fc.ret = Ty::voidT();
        fc.displayName = "goroutine";
        cur = &fc;
        b->SetInsertPoint(llvm::BasicBlock::Create(*ctx, "entry", tramp));
        pushScope();
        llvm::Value* e = tramp->getArg(0);
        std::vector<TV> loaded;
        for (size_t i = 0; i < packTys.size(); ++i)
            loaded.push_back(TV(b->CreateLoad(lts[i], b->CreateStructGEP(packTy, e, (unsigned)i)), packTys[i]));
        size_t first = clo.v ? 1 : 0;
        std::vector<TV> callArgs(loaded.begin() + (long)first, loaded.end());
        TV r = clo.v ? callValue(loaded[0], callArgs) : callInstance(fn, "", nullptr, callArgs);
        flushTemps(0);
        (void)r;
        for (auto& l : loaded) releaseValue(l);
        call("free", llvm::Type::getVoidTy(*ctx), {ptrTy()}, {e});
        popScope();
        b->CreateRetVoid();
        cur = savedCtx;
        restoreBuilder(saved);

        call("yen_go", llvm::Type::getVoidTy(*ctx), {ptrTy(), ptrTy()}, {tramp, env});
    }

    void emitTryCatch(const TryCatchStmt* tc) {
        pushScope();  // owns `finally`, which runs on every way out
        if (tc->finallyBlock) cur->scopes.back().defers.push_back(tc->finallyBlock.get());
        auto* catchBB = newBB("catch");
        auto* endBB = newBB("try.end");
        llvm::Value* errSlot = entryAlloca(ptrTy(), "caught");
        cur->tries.push_back({catchBB, cur->scopes.size(), cur->temps.size(), errSlot});
        emitStmt(tc->tryBlock.get());
        cur->tries.pop_back();
        if (!terminated()) b->CreateBr(endBB);

        b->SetInsertPoint(catchBB);
        llvm::Value* e = b->CreateLoad(ptrTy(), errSlot, "e");
        if (!tc->catchBlock) {  // try/finally: propagate (finally runs while unwinding)
            b->CreateStore(e, errGV());
            emitErrorJump();
            b->SetInsertPoint(endBB);
            popScope();
            return;
        }
        if (!tc->errorTypes.empty()) {
            // catch (A | B as e): the message must mention one of the names.
            llvm::Value* hit = b->getFalse();
            for (auto& t : tc->errorTypes)
                hit = b->CreateOr(hit, fromI8(call("yen_str_contains", i8(), {ptrTy(), ptrTy()}, {e, strConst(t)})));
            auto* yes = newBB("catch.match");
            auto* no = newBB("catch.rethrow");
            b->CreateCondBr(hit, yes, no);
            b->SetInsertPoint(no);
            b->CreateStore(e, errGV());
            emitErrorJump();
            b->SetInsertPoint(yes);
        }
        pushScope();
        own(TV(e, Ty::strT()));                         // the catch variable owns the message
        TV ev(e, Ty::strT());
        ev.owned = true;
        defineLocal(tc->errorVar, ev, false);
        emitStmt(tc->catchBlock.get());
        popScope();
        if (!terminated()) b->CreateBr(endBB);
        b->SetInsertPoint(endBB);
        popScope();
    }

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
        if (catchable()) raise(lit(msg));
        else emitPanic(strConst(msg));
        b->SetInsertPoint(ok);
    }

    llvm::Value* toI8(llvm::Value* boolV) { return b->CreateZExt(boolV, i8()); }
    llvm::Value* fromI8(llvm::Value* v) { return b->CreateICmpNE(v, llvm::ConstantInt::get(i8(), 0)); }

    // ======================================================================
    // OWNERSHIP (automatic reference counting)
    //
    // Strings, arrays and maps live on the heap with a reference count.
    // Aggregates (structs, Option, Result, enums with data, closures) are
    // values that may contain such references. YEN's types cannot form
    // reference cycles, so counting frees everything, deterministically.
    //
    //  * A TV is `owned` when it carries +1 (call results, new strings,
    //    constructors, loads from shared memory). Owned values are recorded as
    //    statement temporaries and released at the end of the statement unless
    //    `take()` moves them into a variable, field, element or return value.
    //  * Loads of local variables are borrowed (+0): nothing else can change a
    //    local while an expression is being evaluated.
    //  * Every exit from a scope (end, return, break, continue, `?`) releases
    //    the owning variables of the scopes it leaves.
    // ======================================================================
    bool hasRC(const Ty& t) {
        switch (t.k) {
            case Ty::Str: case Ty::Array: case Ty::Map: case Ty::Class: case Ty::Chan: case Ty::Atomic: case Ty::Mutex:
            case Ty::Dyn: case Ty::Set: case Ty::Func:
                return true;
            case Ty::Option: return hasRC(*t.elem);
            case Ty::Result: return hasRC(*t.elem) || hasRC(*t.err);
            case Ty::Struct: {
                for (auto& f : structInfo(t.name).types) if (hasRC(f)) return true;
                return false;
            }
            case Ty::Enum: {
                auto& ei = enums[t.name];
                for (auto& vt : ei.fieldTypes) for (auto& f : vt) if (hasRC(f)) return true;
                return false;
            }
            case Ty::Closure:
                for (auto& c : t.clo->types) if (hasRC(c)) return true;
                return false;
            case Ty::Tuple:
                for (auto& c : t.elems) if (hasRC(c)) return true;
                return false;
            default: return false;
        }
    }

    std::map<std::string, llvm::Function*> glueFns;

    // void yen.retain.T(T) / void yen.release.T(T)
    llvm::Function* glue(const Ty& t, bool retain) {
        std::string name = std::string(retain ? "yen.retain." : "yen.release.") + t.str();
        auto it = glueFns.find(name);
        if (it != glueFns.end()) return it->second;
        auto* f = llvm::Function::Create(llvm::FunctionType::get(llvm::Type::getVoidTy(*ctx), {llType(t)}, false),
                                         llvm::Function::InternalLinkage, name, mod.get());
        glueFns[name] = f;
        auto saved = saveBuilder();
        auto* entry = llvm::BasicBlock::Create(*ctx, "entry", f);
        b->SetInsertPoint(entry);
        llvm::Value* v = f->getArg(0);
        auto sub = [&](const Ty& ft, llvm::Value* fv) {
            if (hasRC(ft)) b->CreateCall(glue(ft, retain), {fv});
        };
        auto slotOrNull = [&](const Ty& et) -> llvm::Value* {
            if (!hasRC(et)) return llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(*ctx));
            return slotFn(et, false);
        };
        switch (t.k) {
            case Ty::Str:
                call(retain ? "yen_retain" : "yen_release_str", llvm::Type::getVoidTy(*ctx), {ptrTy()}, {v});
                break;
            case Ty::Array:
                if (retain) call("yen_retain", llvm::Type::getVoidTy(*ctx), {ptrTy()}, {v});
                else call("yen_array_release", llvm::Type::getVoidTy(*ctx), {ptrTy(), i64(), ptrTy()},
                          {v, ci64(sizeOf(*t.elem)), slotOrNull(*t.elem)});
                break;
            case Ty::Map: case Ty::Set:  // a set is a map from each element's text to the element
                if (retain) call("yen_retain", llvm::Type::getVoidTy(*ctx), {ptrTy()}, {v});
                else call("yen_map_release", llvm::Type::getVoidTy(*ctx), {ptrTy(), ptrTy()}, {v, slotOrNull(*t.elem)});
                break;
            case Ty::Class:
                call(retain ? "yen_retain" : "yen_obj_release", llvm::Type::getVoidTy(*ctx), {ptrTy()}, {v});
                break;
            case Ty::Chan:
                call(retain ? "yen_retain" : "yen_chan_release", llvm::Type::getVoidTy(*ctx), {ptrTy()}, {v});
                break;
            case Ty::Atomic:
                call(retain ? "yen_retain" : "yen_atomic_release", llvm::Type::getVoidTy(*ctx), {ptrTy()}, {v});
                break;
            case Ty::Func:
                call(retain ? "yen_retain" : "yen_fn_release", llvm::Type::getVoidTy(*ctx), {ptrTy()}, {v});
                break;
            case Ty::Mutex:
                call(retain ? "yen_retain" : "yen_mutex_release", llvm::Type::getVoidTy(*ctx), {ptrTy()}, {v});
                break;
            case Ty::Dyn:
                if (retain) {
                    call("yen_retain", llvm::Type::getVoidTy(*ctx), {ptrTy()}, {v});
                } else {
                    // Last reference: release the boxed struct's fields, then the box.
                    auto* freeBB = llvm::BasicBlock::Create(*ctx, "dyn.free", f);
                    auto* doneBB = llvm::BasicBlock::Create(*ctx, "dyn.done", f);
                    b->CreateCondBr(fromI8(call("yen_dec_ref", i8(), {ptrTy()}, {v})), freeBB, doneBB);
                    b->SetInsertPoint(freeBB);
                    auto* endBB = llvm::BasicBlock::Create(*ctx, "dyn.freed", f);
                    auto* sw = b->CreateSwitch(b->CreateLoad(i64(), v), endBB);
                    for (auto& sn : traitImpls[t.name]) {
                        if (!hasRC(Ty::structT(sn))) continue;
                        auto* bb = llvm::BasicBlock::Create(*ctx, "dyn." + sn, f);
                        sw->addCase(llvm::cast<llvm::ConstantInt>(ci64(structId(sn))), bb);
                        b->SetInsertPoint(bb);
                        auto& si = structInfo(sn);
                        llvm::Value* payload = b->CreateLoad(si.llty, b->CreateGEP(i8(), v, ci64(16)));
                        b->CreateCall(glue(Ty::structT(sn), false), {payload});
                        b->CreateBr(endBB);
                    }
                    b->SetInsertPoint(endBB);
                    call("yen_free_ref", llvm::Type::getVoidTy(*ctx), {ptrTy()}, {v});
                    b->CreateBr(doneBB);
                    b->SetInsertPoint(doneBB);
                }
                break;
            case Ty::Struct: {
                auto& si = structInfo(t.name);
                for (size_t i = 0; i < si.types.size(); ++i)
                    sub(si.types[i], b->CreateExtractValue(v, {(unsigned)i}));
                break;
            }
            case Ty::Closure:
                for (size_t i = 0; i < t.clo->types.size(); ++i)
                    sub(t.clo->types[i], b->CreateExtractValue(v, {(unsigned)i}));
                break;
            case Ty::Tuple:
                for (size_t i = 0; i < t.elems.size(); ++i)
                    sub(t.elems[i], b->CreateExtractValue(v, {(unsigned)i}));
                break;
            case Ty::Option: case Ty::Result: {
                auto* good = llvm::BasicBlock::Create(*ctx, "good", f);
                auto* bad = llvm::BasicBlock::Create(*ctx, "bad", f);
                auto* done = llvm::BasicBlock::Create(*ctx, "done", f);
                b->CreateCondBr(b->CreateExtractValue(v, {0}), good, bad);
                b->SetInsertPoint(good);
                sub(*t.elem, b->CreateExtractValue(v, {1}));
                b->CreateBr(done);
                b->SetInsertPoint(bad);
                if (t.k == Ty::Result) sub(*t.err, b->CreateExtractValue(v, {2}));
                b->CreateBr(done);
                b->SetInsertPoint(done);
                break;
            }
            case Ty::Enum: {
                auto& ei = enums[t.name];
                auto* done = llvm::BasicBlock::Create(*ctx, "done", f);
                auto* tmp = b->CreateAlloca(ei.llty);
                b->CreateStore(v, tmp);
                auto* sw = b->CreateSwitch(b->CreateExtractValue(v, {0}), done);
                for (size_t vi = 0; vi < ei.variants.size(); ++vi) {
                    bool any = false;
                    for (auto& ft : ei.fieldTypes[vi]) any = any || hasRC(ft);
                    if (!any) continue;
                    auto* bb = llvm::BasicBlock::Create(*ctx, "variant", f);
                    sw->addCase(llvm::cast<llvm::ConstantInt>(ci64((int64_t)vi)), bb);
                    b->SetInsertPoint(bb);
                    llvm::Value* st = b->CreateLoad(ei.variantTys[vi], b->CreateStructGEP(ei.llty, tmp, 1));
                    for (size_t fi = 0; fi < ei.fieldTypes[vi].size(); ++fi)
                        sub(ei.fieldTypes[vi][fi], b->CreateExtractValue(st, {(unsigned)fi}));
                    b->CreateBr(done);
                }
                b->SetInsertPoint(done);
                break;
            }
            default: break;
        }
        b->CreateRetVoid();
        restoreBuilder(saved);
        return f;
    }

    // void yen.slot.(retain|release).T(ptr): applies the glue to *slot.
    llvm::Function* slotFn(const Ty& t, bool retain) {
        std::string name = std::string(retain ? "yen.slot.retain." : "yen.slot.release.") + t.str();
        auto it = glueFns.find(name);
        if (it != glueFns.end()) return it->second;
        auto* f = llvm::Function::Create(llvm::FunctionType::get(llvm::Type::getVoidTy(*ctx), {ptrTy()}, false),
                                         llvm::Function::InternalLinkage, name, mod.get());
        glueFns[name] = f;
        llvm::Function* g = glue(t, retain);
        auto saved = saveBuilder();
        b->SetInsertPoint(llvm::BasicBlock::Create(*ctx, "entry", f));
        b->CreateCall(g, {b->CreateLoad(llType(t), f->getArg(0))});
        b->CreateRetVoid();
        restoreBuilder(saved);
        return f;
    }

    // Slot function for runtime copies (slice, values), or null when not needed.
    llvm::Value* retainSlotOrNull(const Ty& t) {
        if (!hasRC(t)) return llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(*ctx));
        return slotFn(t, true);
    }

    void retainValue(const TV& v) { if (hasRC(v.t)) b->CreateCall(glue(v.t, true), {v.v}); }
    void releaseValue(const TV& v) { if (hasRC(v.t)) b->CreateCall(glue(v.t, false), {v.v}); }

    // Records a fresh +1 value as a statement temporary.
    TV own(TV v) {
        if (!v.v || !hasRC(v.t)) { v.owned = false; return v; }
        v.owned = true;
        cur->temps.push_back(Temp{v, nullptr});
        return v;
    }

    // Moves a value into storage: an owned temporary is transferred (no
    // longer released at statement end); a borrowed value is retained.
    TV take(TV v) {
        if (!v.v || !hasRC(v.t)) return v;
        if (v.owned) {
            for (size_t i = cur->temps.size(); i > 0; --i) {
                if (cur->temps[i - 1].v.v == v.v && !cur->temps[i - 1].slot) {
                    if (i - 1 < cur->tempFloor) fail("internal: value moved out of an enclosing loop iteration");
                    cur->temps.erase(cur->temps.begin() + (long)(i - 1));
                    return v;
                }
            }
            fail("internal: owned value is not a pending temporary");
        }
        retainValue(v);
        v.owned = true;
        return v;
    }

    void emitReleaseTemp(const Temp& t) {
        if (t.slot) releaseValue(TV(b->CreateLoad(llType(t.v.t), t.slot), t.v.t));
        else releaseValue(t.v);
    }

    // Releases temporaries above `mark` and forgets them.
    void flushTemps(size_t mark) {
        while (cur->temps.size() > mark) {
            if (!terminated()) emitReleaseTemp(cur->temps.back());
            cur->temps.pop_back();
        }
    }

    // Emits releases for temporaries above `mark` without forgetting them
    // (for early exits; the fall-through path still owns them).
    void emitReleaseTempsAbove(size_t mark) {
        for (size_t i = cur->temps.size(); i > mark; --i) emitReleaseTemp(cur->temps[i - 1]);
    }

    // Load from memory others can modify (globals, fields, elements): +1.
    TV loadShared(llvm::Value* ptr, const Ty& t, const std::string& name = "") {
        TV v(b->CreateLoad(llType(t), ptr, name), t);
        if (!hasRC(t)) return v;
        retainValue(v);
        return own(v);
    }

    // Keeps a private copy of a value in an alloca for the rest of the
    // statement (method receivers that are rvalues or borrowed). The copy is
    // released from the alloca, so methods may replace its fields.
    llvm::Value* pinToSlot(TV v) {
        auto* slot = entryAlloca(llType(v.t), "pinned");
        if (hasRC(v.t)) {
            v = take(v);
            b->CreateStore(v.v, slot);
            cur->temps.push_back(Temp{TV(v.v, v.t), slot});
        } else {
            b->CreateStore(v.v, slot);
        }
        return slot;
    }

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

    void releaseScopeVars(const Scope& s) {
        for (auto it = s.owned.rbegin(); it != s.owned.rend(); ++it)
            releaseValue(TV(b->CreateLoad(llType(it->second), it->first), it->second));
    }

    void popScope() {
        Scope pending;
        pending.defers = std::move(cur->scopes.back().defers);
        cur->scopes.back().defers.clear();
        if (!terminated()) emitDefers(pending);
        if (!terminated()) releaseScopeVars(cur->scopes.back());
        cur->scopes.pop_back();
    }

    // For return/break/continue/`?`: run defers and release owning variables
    // of every scope deeper than `depth`, innermost first.
    void unwindTo(size_t depth) {
        for (size_t i = cur->scopes.size(); i > depth; --i) {
            Scope copy;
            copy.defers = cur->scopes[i - 1].defers;
            emitDefers(copy);
            if (!terminated()) releaseScopeVars(cur->scopes[i - 1]);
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

    struct VarRef { llvm::Value* ptr; Ty t; bool mut; bool captured = false; bool owning = true; bool global = false; };

    bool lookupVar(const std::string& name, VarRef& out) {
        if (Var* v = lookupLocal(name)) { out = {v->ptr, v->t, v->mut, v->captured, v->owning, false}; return true; }
        auto g = globals.find(name);
        if (g != globals.end()) { out = {g->second.gv, g->second.t, g->second.mut, false, true, true}; return true; }
        return false;
    }

    // Reads a variable: locals are borrowed, globals are shared memory.
    TV loadVar(const VarRef& r, const std::string& name) {
        if (r.global) return loadShared(r.ptr, r.t, name);
        return TV(b->CreateLoad(llType(r.t), r.ptr, name), r.t);
    }

    // Stores into a variable/field/element slot, releasing the previous value.
    void storeReplacing(llvm::Value* slot, TV v) {
        v = take(v);
        if (hasRC(v.t)) releaseValue(TV(b->CreateLoad(llType(v.t), slot), v.t));
        b->CreateStore(v.v, slot);
    }

    [[noreturn]] void failImmutable(const std::string& name, const VarRef& r) {
        if (r.captured)
            fail("cannot assign to `" + name + "` inside a lambda: closures capture variables by value");
        fail("cannot assign twice to immutable variable `" + name + "` (declare it with `var`)");
    }

    std::vector<LLVMCodeGen::TypeNote> typeNotes;  // for the language server
    void noteType(const std::string& name, const Ty& t) {
        if (typeNotes.size() < 100000) typeNotes.push_back({curLine, name, t.str()});
    }

    void defineLocal(const std::string& name, TV val, bool mut, bool owning = true) {
        if (val.t.k == Ty::Void) fail("cannot bind `" + name + "` to a value of type void");
        noteType(name, val.t);
        llvm::AllocaInst* a = entryAlloca(llType(val.t), name);
        if (owning && hasRC(val.t)) {
            val = take(val);
            cur->scopes.back().owned.push_back({a, val.t});
        }
        b->CreateStore(val.v, a);
        cur->scopes.back().vars[name] = Var{a, val.t, mut, false, owning};
        declareDebugVar(name, a, val.t);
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
            si.typeParams = st->typeParams;
            si.generic = !st->typeParams.empty();
            for (auto* m : st->methods) si.methods[m->name] = m;
            si.llty = llvm::StructType::create(*ctx, "struct." + st->name);
            structs[st->name] = std::move(si);
        } else if (auto* im = dynamic_cast<const ImplStmt*>(s)) {
            pendingImpls.push_back(im);
        } else if (auto* tr = dynamic_cast<const TraitStmt*>(s)) {
            traits[tr->name] = tr;
        } else if (auto* en = dynamic_cast<const EnumStmt*>(s)) {
            if (enums.count(en->name) || structs.count(en->name)) fail("type `" + en->name + "` is defined more than once");
            EnumInfo ei;
            ei.decl = en;
            ei.variants = en->values;
            for (size_t i = 0; i < en->values.size(); ++i) {
                ei.fieldNames.push_back(i < en->variantParams.size() ? en->variantParams[i] : std::vector<std::string>{});
                if (!ei.fieldNames.back().empty()) ei.hasData = true;
            }
            ei.typeParams = en->typeParams;
            ei.generic = !en->typeParams.empty();
            if (ei.hasData && !ei.generic) ei.llty = llvm::StructType::create(*ctx, "enum." + en->name);
            enums[en->name] = ei;
        } else if (auto* ex = dynamic_cast<const ExternBlock*>(s)) {
            pendingExterns.push_back(ex);
        } else if (auto* imp = dynamic_cast<const ImportStmt*>(s)) {
            collectImport(imp->path, imp->alias);
        } else if (auto* cl = dynamic_cast<const ClassStmt*>(s)) {
            if (classes.count(cl->name) || structs.count(cl->name) || enums.count(cl->name))
                fail("type `" + cl->name + "` is defined more than once");
            ClassInfo ci;
            ci.decl = cl;
            ci.name = cl->name;
            ci.parent = cl->parentName;
            ci.typeParams = cl->typeParams;
            ci.generic = !cl->typeParams.empty();
            ci.id = ci.generic ? -1 : (int)classOrder.size();
            for (size_t i = 0; i < cl->methods.size(); ++i) {
                ci.methods[cl->methods[i]->name] = cl->methods[i].get();
                if (i < cl->methodAccess.size() && cl->methodAccess[i] == AccessModifier::Private)
                    ci.privateMethods.insert(cl->methods[i]->name);
            }
            for (auto& g : cl->getters) ci.getters[g->name] = g.get();
            for (auto& st : cl->setters) ci.setters[st->name] = st.get();
            for (auto& sm : cl->staticMethods) ci.statics[sm->name] = sm.get();
            classes[cl->name] = ci;
            if (!ci.generic) classOrder.push_back(cl->name);
        } else {
            if (topFile) mainStmts.push_back(s);
        }
    }

    std::vector<const ImplStmt*> pendingImpls;
    std::vector<const ExternBlock*> pendingExterns;

    // Package dependencies from yen.toml: name -> entry file.
    std::map<std::string, std::string> packages;
    // Directory of the file whose imports are being resolved (innermost last).
    std::vector<std::string> importDirs;

    // ---- namespaced modules: import "x" as m;
    // Every top-level declaration of the module is renamed m::name, and so are
    // the module's own references to them (calls, constructors, types,
    // patterns, impls), so its names never collide with anyone else's.
    struct Prefixer {
        CodeGenImpl& g;
        std::string alias;
        std::set<std::string> decls;
        std::function<void(CallExpr*)> onCall = nullptr;  // optional rewrite hook
        std::string q(const std::string& n) const { return decls.count(n) ? alias + "::" + n : n; }
        void name(std::string& n) const { n = q(n); }
        void type(std::string& t) const {  // rewrite identifiers inside a type string
            std::string out, word;
            for (size_t i = 0; i <= t.size(); ++i) {
                char c = i < t.size() ? t[i] : ' ';
                if (std::isalnum((unsigned char)c) || c == '_') { word += c; continue; }
                if (!word.empty()) {
                    bool qualified = out.size() >= 2 && out.compare(out.size() - 2, 2, "::") == 0;
                    out += qualified ? word : q(word);
                    word.clear();
                }
                if (i < t.size()) out += c;
            }
            t = out;
        }
        void fn(FunctionStmt* f) {
            if (!f) return;
            for (auto& pt : f->parameterTypes) type(pt);
            type(f->returnType);
            for (auto& d : f->parameterDefaults) expr(d.get());
            stmt(f->body.get());
        }
        void pat(Pattern* p) {
            if (!p) return;
            if (auto* x = dynamic_cast<VariantPattern*>(p)) { name(x->enumName); for (auto& a : x->args) pat(a.get()); }
            else if (auto* x = dynamic_cast<StructPattern*>(p)) { name(x->structName); for (auto& f : x->fields) pat(f.second.get()); }
            else if (auto* x = dynamic_cast<GuardedPattern*>(p)) { pat(x->pattern.get()); expr(x->guard.get()); }
            else if (auto* x = dynamic_cast<OrPattern*>(p)) { for (auto& a : x->patterns) pat(a.get()); }
            else if (auto* x = dynamic_cast<TuplePattern*>(p)) { for (auto& a : x->patterns) pat(a.get()); }
        }
        void expr(Expression* e) {
            if (!e) return;
            if (auto* x = dynamic_cast<VariableExpr*>(e)) { name(x->name); if (!x->typeArgs.empty()) type(x->typeArgs); return; }
            if (auto* x = dynamic_cast<BinaryExpr*>(e)) { expr(x->left.get()); expr(x->right.get()); return; }
            if (auto* x = dynamic_cast<UnaryExpr*>(e)) { expr(x->right.get()); return; }
            if (auto* x = dynamic_cast<CallExpr*>(e)) {
                if (onCall) onCall(x);
                expr(x->callee.get());
                for (auto& a : x->arguments) expr(a.get());
                return;
            }
            if (auto* x = dynamic_cast<GetExpr*>(e)) { expr(x->object.get()); return; }
            if (auto* x = dynamic_cast<IndexExpr*>(e)) { expr(x->listExpr.get()); expr(x->indexExpr.get()); return; }
            if (auto* x = dynamic_cast<SliceExpr*>(e)) { expr(x->object.get()); expr(x->start.get()); expr(x->end.get()); return; }
            if (auto* x = dynamic_cast<ListExpr*>(e)) { for (auto& a : x->elements) expr(a.get()); return; }
            if (auto* x = dynamic_cast<TupleExpr*>(e)) { for (auto& a : x->elements) expr(a.get()); return; }
            if (auto* x = dynamic_cast<MapExpr*>(e)) { for (auto& [k, v] : x->pairs) { expr(k.get()); expr(v.get()); } return; }
            if (auto* x = dynamic_cast<TernaryExpr*>(e)) { expr(x->condition.get()); expr(x->thenExpr.get()); expr(x->elseExpr.get()); return; }
            if (auto* x = dynamic_cast<CastExpr*>(e)) { expr(x->expression.get()); type(x->targetType); return; }
            if (auto* x = dynamic_cast<IsExpr*>(e)) { expr(x->object.get()); name(x->typeName); return; }
            if (auto* x = dynamic_cast<InterpolatedStringExpr*>(e)) { for (auto& part : g.interpParts(x)) expr(part.second.get()); return; }
            if (auto* x = dynamic_cast<LambdaExpr*>(e)) { expr(x->body.get()); stmt(x->blockBody.get()); return; }
            if (auto* x = dynamic_cast<PipeExpr*>(e)) { expr(x->value.get()); expr(x->function.get()); return; }
            if (auto* x = dynamic_cast<NullCoalesceExpr*>(e)) { expr(x->left.get()); expr(x->right.get()); return; }
            if (auto* x = dynamic_cast<TryExpr*>(e)) { expr(x->expression.get()); return; }
            if (auto* x = dynamic_cast<ChainedComparisonExpr*>(e)) { for (auto& o : x->operands) expr(o.get()); return; }
            if (auto* x = dynamic_cast<RangeExpr*>(e)) { expr(x->start.get()); expr(x->end.get()); return; }
            if (auto* x = dynamic_cast<SpreadExpr*>(e)) { expr(x->expression.get()); return; }
        }
        void stmt(Statement* s) {
            if (!s) return;
            if (auto* x = dynamic_cast<BlockStmt*>(s)) { for (auto& st : x->statements) stmt(st.get()); return; }
            if (auto* x = dynamic_cast<PrintStmt*>(s)) { expr(x->expression.get()); return; }
            if (auto* x = dynamic_cast<LetStmt*>(s)) { expr(x->expression.get()); if (x->typeAnnotation) type(*x->typeAnnotation); return; }
            if (auto* x = dynamic_cast<ConstStmt*>(s)) { expr(x->expression.get()); type(x->typeAnnotation); return; }
            if (auto* x = dynamic_cast<AssignStmt*>(s)) { expr(x->expression.get()); return; }
            if (auto* x = dynamic_cast<CompoundAssignStmt*>(s)) { expr(x->expression.get()); return; }
            if (auto* x = dynamic_cast<SetStmt*>(s)) { expr(x->object.get()); expr(x->index.get()); expr(x->value.get()); return; }
            if (auto* x = dynamic_cast<IndexAssignStmt*>(s)) { expr(x->listExpr.get()); expr(x->indexExpr.get()); expr(x->valueExpr.get()); return; }
            if (auto* x = dynamic_cast<IfStmt*>(s)) { expr(x->condition.get()); stmt(x->thenBranch.get()); stmt(x->elseBranch.get()); return; }
            if (auto* x = dynamic_cast<WhileStmt*>(s)) { expr(x->condition.get()); stmt(x->body.get()); return; }
            if (auto* x = dynamic_cast<DoWhileStmt*>(s)) { expr(x->condition.get()); stmt(x->body.get()); return; }
            if (auto* x = dynamic_cast<LoopStmt*>(s)) { stmt(x->body.get()); return; }
            if (auto* x = dynamic_cast<ForStmt*>(s)) { expr(x->iterable.get()); stmt(x->body.get()); return; }
            if (auto* x = dynamic_cast<ForDestructureStmt*>(s)) { expr(x->iterable.get()); stmt(x->body.get()); return; }
            if (auto* x = dynamic_cast<DestructureLetStmt*>(s)) { expr(x->expression.get()); return; }
            if (auto* x = dynamic_cast<ObjectDestructureLetStmt*>(s)) { expr(x->expression.get()); return; }
            if (auto* x = dynamic_cast<RepeatStmt*>(s)) { expr(x->count.get()); stmt(x->body.get()); return; }
            if (auto* x = dynamic_cast<ReturnStmt*>(s)) { expr(x->value.get()); return; }
            if (auto* x = dynamic_cast<ExpressionStmt*>(s)) { expr(x->expression.get()); return; }
            if (auto* x = dynamic_cast<MatchStmt*>(s)) {
                expr(x->expr.get());
                for (auto& arm : x->arms) { pat(arm.pattern.get()); stmt(arm.body.get()); }
                return;
            }
            if (auto* x = dynamic_cast<SwitchStmt*>(s)) {
                expr(x->expr.get());
                for (auto& [v, b] : x->cases) { expr(v.get()); stmt(b.get()); }
                stmt(x->defaultCase.get());
                return;
            }
            if (auto* x = dynamic_cast<DeferStmt*>(s)) { stmt(x->statement.get()); return; }
            if (auto* x = dynamic_cast<AssertStmt*>(s)) { expr(x->condition.get()); return; }
            if (auto* x = dynamic_cast<ThrowStmt*>(s)) { expr(x->expression.get()); return; }
            if (auto* x = dynamic_cast<TryCatchStmt*>(s)) { stmt(x->tryBlock.get()); stmt(x->catchBlock.get()); stmt(x->finallyBlock.get()); return; }
            if (auto* x = dynamic_cast<GoStmt*>(s)) { expr(x->expression.get()); return; }
            if (auto* x = dynamic_cast<SelectStmt*>(s)) {
                for (auto& a : x->arms) { expr(a.channel.get()); expr(a.value.get()); stmt(a.body.get()); }
                return;
            }
            if (auto* x = dynamic_cast<ExportStmt*>(s)) { stmt(x->statement.get()); return; }
            // declarations
            if (auto* x = dynamic_cast<FunctionStmt*>(s)) { name(x->name); fn(x); return; }
            if (auto* x = dynamic_cast<StructStmt*>(s)) {
                name(x->name);
                for (auto& ft : x->fieldTypes) type(ft);
                for (auto* m : x->methods) fn(m);
                return;
            }
            if (auto* x = dynamic_cast<EnumStmt*>(s)) {
                name(x->name);
                for (auto& vt : x->variantParamTypes) for (auto& t : vt) type(t);
                return;
            }
            if (auto* x = dynamic_cast<ClassStmt*>(s)) {
                name(x->name);
                name(x->parentName);
                for (auto& ft : x->fieldTypes) type(ft);
                for (auto& m : x->methods) fn(m.get());
                for (auto& m : x->staticMethods) fn(m.get());
                for (auto& sf : x->staticFields) expr(sf.second.get());
                return;
            }
            if (auto* x = dynamic_cast<TraitStmt*>(s)) { name(x->name); for (auto& m : x->defaultMethods) fn(m.get()); return; }
            if (auto* x = dynamic_cast<ImplStmt*>(s)) {
                name(x->className);
                name(x->traitName);
                for (auto& m : x->methods) fn(m.get());
                return;
            }
        }
    };

    void prefixModule(std::vector<std::unique_ptr<Statement>>& ast, const std::string& alias) {
        Prefixer px{*this, alias, {}};
        for (auto& st : ast) {
            Statement* s = st.get();
            if (auto* e = dynamic_cast<ExportStmt*>(s)) s = e->statement.get();
            if (auto* x = dynamic_cast<FunctionStmt*>(s)) px.decls.insert(x->name);
            else if (auto* x = dynamic_cast<StructStmt*>(s)) px.decls.insert(x->name);
            else if (auto* x = dynamic_cast<EnumStmt*>(s)) px.decls.insert(x->name);
            else if (auto* x = dynamic_cast<ClassStmt*>(s)) px.decls.insert(x->name);
            else if (auto* x = dynamic_cast<TraitStmt*>(s)) px.decls.insert(x->name);
        }
        for (auto& st : ast) px.stmt(st.get());
    }

    void collectImport(const std::string& path, const std::string& alias = "") {
        // Interpreter modules whose functions are built into yenc.
        static const std::set<std::string> builtinModules = {"async", "regex", "net.socket", "net.http", "net", "os", "path", "math", "datetime", "set", "csv", "color", "testing"};
        if (builtinModules.count(path)) return;
        std::string here = importDirs.empty() ? sourceDir : importDirs.back();
        std::vector<std::string> candidates;
        auto pkg = packages.find(path);
        if (pkg != packages.end()) {
            candidates.push_back(pkg->second);
        } else {
            candidates = {here + "/" + path, sourceDir + "/" + path, path};
            if (path.find(".yen") == std::string::npos) {
                candidates.push_back(here + "/" + path + ".yen");
                candidates.push_back(sourceDir + "/" + path + ".yen");
                candidates.push_back(path + ".yen");
            }
        }
        for (const auto& c : candidates) {
            std::ifstream in(c);
            if (!in) continue;
            char real[4096];
            std::string key = realpath(c.c_str(), real) ? std::string(real) : c;  // one load per file
            std::string loadKey = alias.empty() ? key : key + "#" + alias;
            if (importedFiles.count(loadKey)) return;
            importedFiles.insert(loadKey);
            std::stringstream ss;
            ss << in.rdbuf();
            Lexer lx(ss.str());
            auto toks = lx.tokenize();
            Parser p(toks);
            auto ast = p.parse();
            if (p.hadError()) fail("failed to parse imported module `" + path + "`");
            if (!alias.empty()) prefixModule(ast, alias);
            importedAsts.push_back(std::move(ast));
            int saved = curLine;
            // Imported modules contribute declarations only; their own imports
            // resolve relative to their directory.
            size_t slash = key.find_last_of('/');
            importDirs.push_back(slash == std::string::npos ? "." : key.substr(0, slash));
            collect(importedAsts.back(), false);
            importDirs.pop_back();
            curLine = saved;
            return;
        }
        fail("cannot find module `" + path + "`");
    }

    // ---- which functions may throw (a fixpoint over the call graph)
    // A function throws when its body can let an error escape: a `throw`, or
    // a call to a throwing function or method, outside a catch-all `try`.
    // Lambdas do not throw: an error escaping a closure is a panic.
    std::set<const FunctionStmt*> throwingFns;
    std::set<std::string> throwingMethods;  // method names with a throwing implementation
    bool throwingOperators = false;

    bool exprThrows(const Expression* e) {
        if (!e) return false;
        if (auto* x = dynamic_cast<const CallExpr*>(e)) {
            if (auto* v = dynamic_cast<const VariableExpr*>(x->callee.get())) {
                auto f = functions.find(v->name);
                if (f != functions.end() && throwingFns.count(f->second)) return true;
                if (classes.count(v->name) && throwingMethods.count("init")) return true;
            } else if (auto* g = dynamic_cast<const GetExpr*>(x->callee.get())) {
                if (throwingMethods.count(g->name)) return true;
            } else if (auto* sp = dynamic_cast<const SuperExpr*>(x->callee.get())) {
                if (throwingMethods.count(sp->methodName)) return true;
            }
            if (exprThrows(x->callee.get())) return true;
            for (auto& a : x->arguments) if (exprThrows(a.get())) return true;
            return false;
        }
        if (auto* x = dynamic_cast<const GetExpr*>(e))
            return throwingMethods.count(x->name) || exprThrows(x->object.get());  // getters
        if (auto* x = dynamic_cast<const BinaryExpr*>(e))
            return throwingOperators || exprThrows(x->left.get()) || exprThrows(x->right.get());
        if (auto* x = dynamic_cast<const UnaryExpr*>(e)) return throwingOperators || exprThrows(x->right.get());
        if (auto* x = dynamic_cast<const IndexExpr*>(e)) return exprThrows(x->listExpr.get()) || exprThrows(x->indexExpr.get());
        if (auto* x = dynamic_cast<const SliceExpr*>(e))
            return exprThrows(x->object.get()) || exprThrows(x->start.get()) || exprThrows(x->end.get());
        if (auto* x = dynamic_cast<const ListExpr*>(e)) {
            for (auto& a : x->elements) if (exprThrows(a.get())) return true;
            return false;
        }
        if (auto* x = dynamic_cast<const MapExpr*>(e)) {
            for (auto& [k, v] : x->pairs) if (exprThrows(k.get()) || exprThrows(v.get())) return true;
            return false;
        }
        if (auto* x = dynamic_cast<const TernaryExpr*>(e))
            return exprThrows(x->condition.get()) || exprThrows(x->thenExpr.get()) || exprThrows(x->elseExpr.get());
        if (auto* x = dynamic_cast<const CastExpr*>(e)) return exprThrows(x->expression.get());
        if (auto* x = dynamic_cast<const InterpolatedStringExpr*>(e)) {
            for (auto& part : interpParts(x)) if (exprThrows(part.second.get())) return true;
            return false;
        }
        if (auto* x = dynamic_cast<const PipeExpr*>(e)) {
            if (auto* v = dynamic_cast<const VariableExpr*>(x->function.get())) {
                auto f = functions.find(v->name);
                if (f != functions.end() && throwingFns.count(f->second)) return true;
            }
            return exprThrows(x->value.get()) || exprThrows(x->function.get());
        }
        if (auto* x = dynamic_cast<const NullCoalesceExpr*>(e)) return exprThrows(x->left.get()) || exprThrows(x->right.get());
        if (auto* x = dynamic_cast<const TryExpr*>(e)) return exprThrows(x->expression.get());
        if (auto* x = dynamic_cast<const ChainedComparisonExpr*>(e)) {
            for (auto& o : x->operands) if (exprThrows(o.get())) return true;
            return false;
        }
        if (auto* x = dynamic_cast<const RangeExpr*>(e)) return exprThrows(x->start.get()) || exprThrows(x->end.get());
        if (auto* x = dynamic_cast<const SpreadExpr*>(e)) return exprThrows(x->expression.get());
        return false;
    }

    bool stmtThrows(const Statement* s) {
        if (!s) return false;
        if (dynamic_cast<const ThrowStmt*>(s)) return true;
        if (auto* x = dynamic_cast<const TryCatchStmt*>(s)) {
            if ((!x->catchBlock || !x->errorTypes.empty()) && stmtThrows(x->tryBlock.get())) return true;  // propagates
            return stmtThrows(x->catchBlock.get()) || stmtThrows(x->finallyBlock.get());
        }
        if (auto* x = dynamic_cast<const BlockStmt*>(s)) {
            for (auto& st : x->statements) if (stmtThrows(st.get())) return true;
            return false;
        }
        if (auto* x = dynamic_cast<const PrintStmt*>(s)) return exprThrows(x->expression.get());
        if (auto* x = dynamic_cast<const LetStmt*>(s)) return exprThrows(x->expression.get());
        if (auto* x = dynamic_cast<const ConstStmt*>(s)) return exprThrows(x->expression.get());
        if (auto* x = dynamic_cast<const AssignStmt*>(s)) return exprThrows(x->expression.get());
        if (auto* x = dynamic_cast<const CompoundAssignStmt*>(s)) return throwingOperators || exprThrows(x->expression.get());
        if (auto* x = dynamic_cast<const SetStmt*>(s))
            return exprThrows(x->object.get()) || exprThrows(x->index.get()) || exprThrows(x->value.get());
        if (auto* x = dynamic_cast<const IndexAssignStmt*>(s))
            return exprThrows(x->listExpr.get()) || exprThrows(x->indexExpr.get()) || exprThrows(x->valueExpr.get());
        if (auto* x = dynamic_cast<const IfStmt*>(s))
            return exprThrows(x->condition.get()) || stmtThrows(x->thenBranch.get()) || stmtThrows(x->elseBranch.get());
        if (auto* x = dynamic_cast<const WhileStmt*>(s)) return exprThrows(x->condition.get()) || stmtThrows(x->body.get());
        if (auto* x = dynamic_cast<const DoWhileStmt*>(s)) return exprThrows(x->condition.get()) || stmtThrows(x->body.get());
        if (auto* x = dynamic_cast<const LoopStmt*>(s)) return stmtThrows(x->body.get());
        if (auto* x = dynamic_cast<const ForStmt*>(s)) return exprThrows(x->iterable.get()) || stmtThrows(x->body.get());
        if (auto* x = dynamic_cast<const ForDestructureStmt*>(s)) return exprThrows(x->iterable.get()) || stmtThrows(x->body.get());
        if (auto* x = dynamic_cast<const DestructureLetStmt*>(s)) return exprThrows(x->expression.get());
        if (auto* x = dynamic_cast<const ObjectDestructureLetStmt*>(s)) return exprThrows(x->expression.get());
        if (auto* x = dynamic_cast<const RepeatStmt*>(s)) return exprThrows(x->count.get()) || stmtThrows(x->body.get());
        if (auto* x = dynamic_cast<const ReturnStmt*>(s)) return exprThrows(x->value.get());
        if (auto* x = dynamic_cast<const ExpressionStmt*>(s)) return exprThrows(x->expression.get());
        if (auto* x = dynamic_cast<const MatchStmt*>(s)) {
            if (exprThrows(x->expr.get())) return true;
            for (auto& arm : x->arms) {
                if (auto* g = dynamic_cast<const GuardedPattern*>(arm.pattern.get()))
                    if (exprThrows(g->guard.get())) return true;
                if (stmtThrows(arm.body.get())) return true;
            }
            return false;
        }
        if (auto* x = dynamic_cast<const SwitchStmt*>(s)) {
            if (exprThrows(x->expr.get())) return true;
            for (auto& [v, b] : x->cases) if (exprThrows(v.get()) || stmtThrows(b.get())) return true;
            return stmtThrows(x->defaultCase.get());
        }
        if (auto* x = dynamic_cast<const DeferStmt*>(s)) return stmtThrows(x->statement.get());
        if (auto* x = dynamic_cast<const AssertStmt*>(s)) return exprThrows(x->condition.get());
        if (auto* x = dynamic_cast<const SelectStmt*>(s)) {
            for (auto& a : x->arms)
                if (exprThrows(a.channel.get()) || exprThrows(a.value.get()) || stmtThrows(a.body.get())) return true;
            return false;
        }
        return false;
    }

    void computeThrows() {
        std::vector<const FunctionStmt*> all;
        for (auto& [n, f] : functions) all.push_back(f);
        for (auto& [n, si] : structs) for (auto& [m, f] : si.methods) all.push_back(f);
        for (auto& [n, ci] : classes) {
            for (auto& [m, f] : ci.methods) all.push_back(f);
            for (auto& [m, f] : ci.getters) all.push_back(f);
            for (auto& [m, f] : ci.setters) all.push_back(f);
            for (auto& [m, f] : ci.statics) all.push_back(f);
        }
        for (bool changed = true; changed;) {
            changed = false;
            for (auto* f : all) {
                if (!f || !f->body || throwingFns.count(f) || !stmtThrows(f->body.get())) continue;
                throwingFns.insert(f);
                throwingMethods.insert(f->name);
                if (f->name.rfind("__", 0) == 0) throwingOperators = true;
                changed = true;
            }
        }
    }

    void resolveDeclarations() {
        // Struct field types (may reference other structs).
        for (auto& [name, si] : structs) {
            if (si.generic) continue;  // typed per instantiation
            curLine = si.decl->location.line;
            for (size_t i = 0; i < si.fields.size(); ++i) {
                const std::string& ft = i < si.decl->fieldTypes.size() ? si.decl->fieldTypes[i] : "";
                if (ft.empty())
                    fail("struct `" + name + "`: field `" + si.fields[i] +
                         "` needs a type for native compilation (e.g. `" + si.fields[i] + ": int;`)");
                si.types.push_back(parseType(ft));
            }
        }
        // Variant field types of enums with data.
        for (auto& [name, ei] : enums) {
            if (!ei.hasData || ei.generic) continue;
            curLine = ei.decl->location.line;
            for (size_t v = 0; v < ei.variants.size(); ++v) {
                std::vector<Ty> tys;
                for (size_t f = 0; f < ei.fieldNames[v].size(); ++f) {
                    const auto& types = ei.decl->variantParamTypes;
                    std::string ft = v < types.size() && f < types[v].size() ? types[v][f] : "";
                    if (ft.empty())
                        fail("enum `" + name + "`: field `" + ei.fieldNames[v][f] + "` of variant `" + ei.variants[v] +
                             "` needs a type for native compilation (e.g. `" + ei.fieldNames[v][f] + ": float`)");
                    tys.push_back(parseType(ft));
                }
                ei.fieldTypes.push_back(tys);
            }
        }

        // Lay out structs and tagged unions in dependency order (a by-value
        // field needs its type's layout first); detect by-value recursion.
        std::set<std::string> visiting;
        std::function<void(const std::string&)> resolve;
        std::function<void(const Ty&)> resolveDeps = [&](const Ty& t) {
            if ((t.k == Ty::Struct) || (t.k == Ty::Enum && enums[t.name].hasData)) resolve(t.name);
            else if (t.k == Ty::Option) resolveDeps(*t.elem);
            else if (t.k == Ty::Result) { resolveDeps(*t.elem); resolveDeps(*t.err); }
        };
        resolve = [&](const std::string& n) {
            bool isStruct = structs.count(n) > 0;
            if (isStruct ? structs[n].resolved : enums[n].resolved) return;
            if (visiting.count(n))
                fail("type `" + n + "` contains itself by value; use an array field to make it indirect");
            visiting.insert(n);
            if (isStruct) {
                auto& si = structs[n];
                std::vector<llvm::Type*> body;
                for (auto& t : si.types) {
                    resolveDeps(t);
                    body.push_back(llType(t));
                }
                si.llty->setBody(body);
                si.resolved = true;
            } else {
                auto& ei = enums[n];
                uint64_t maxSize = 0;
                for (auto& vt : ei.fieldTypes) {
                    std::vector<llvm::Type*> fs;
                    for (auto& t : vt) {
                        resolveDeps(t);
                        fs.push_back(llType(t));
                    }
                    auto* st = llvm::StructType::get(*ctx, fs);
                    ei.variantTys.push_back(st);
                    maxSize = std::max<uint64_t>(maxSize, mod->getDataLayout().getTypeAllocSize(st));
                }
                ei.llty->setBody({i64(), llvm::ArrayType::get(i64(), (maxSize + 7) / 8)});
                ei.resolved = true;
            }
            visiting.erase(n);
        };
        for (auto& [name, si] : structs) if (!si.generic && si.base.empty()) resolve(name);
        for (auto& [name, ei] : enums) if (ei.hasData && !ei.generic) resolve(name);

        // impl blocks: attach methods (and trait defaults) to structs.
        prepareClasses();
        for (auto* im : pendingImpls) {
            curLine = im->location.line;
            if (classes.count(im->className)) {
                auto& ci = classes[im->className];
                for (const auto& m : im->methods) ci.methods[m->name] = m.get();
                if (!im->traitName.empty()) applyTraitToClass(ci, im->traitName);
                continue;
            }
            if (enums.count(im->className) && !structs.count(im->className)) {
                auto& ei = enums[im->className];
                if (ei.generic) fail("methods on generic enums are not supported by yenc yet");
                if (!im->traitName.empty()) fail("traits on enums are not supported by yenc yet; use `impl " + im->className + " { ... }`");
                for (const auto& m : im->methods) {
                    if (ei.methods.count(m->name))
                        fail("method `" + im->className + "." + m->name + "` is defined more than once");
                    ei.methods[m->name] = m.get();
                }
                continue;
            }
            auto it = structs.find(im->className);
            if (it == structs.end()) fail("impl for unknown type `" + im->className + "`");
            for (const auto& m : im->methods) {
                if (it->second.methods.count(m->name))
                    fail("method `" + im->className + "." + m->name + "` is defined more than once");
                it->second.methods[m->name] = m.get();
            }
            if (!im->traitName.empty()) {
                auto tr = traits.find(im->traitName);
                if (tr == traits.end()) fail("unknown trait `" + im->traitName + "`");
                traitImpls[im->traitName].push_back(im->className);
                for (const auto& d : tr->second->defaultMethods)
                    if (!it->second.methods.count(d->name)) it->second.methods[d->name] = d.get();
                for (const auto& req : tr->second->requiredMethods)
                    if (!it->second.methods.count(req))
                        fail("struct `" + im->className + "` does not implement `" + req +
                             "` required by trait `" + im->traitName + "`");
            }
        }

        // The class name table is built at the end (generic instantiations add classes).

        // Enum name tables for printing.
        for (auto& [name, ei] : enums) {
            if (ei.generic) continue;
            std::vector<llvm::Constant*> names;
            for (auto& v : ei.variants) {
                names.push_back(strConst(unqualified(name) + "." + v));  // immortal YEN strings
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

    // ---- classes: hierarchy, inherited fields, traits
    std::map<std::string, std::set<std::string>> classTraits;  // class -> traits it implements

    void applyTraitToClass(ClassInfo& ci, const std::string& traitName) {
        auto tr = traits.find(traitName);
        if (tr == traits.end()) fail("unknown trait `" + traitName + "`");
        classTraits[ci.name].insert(traitName);
        for (const auto& d : tr->second->defaultMethods)
            if (!findMethod(ci.name, d->name).second) ci.methods[d->name] = d.get();
        for (const auto& req : tr->second->requiredMethods)
            if (!findMethod(ci.name, req).second)
                fail("class `" + ci.name + "` does not implement `" + req + "` required by trait `" + traitName + "`");
    }

    // `name` by value: preparing may instantiate generic classes, which grows classOrder.
    void prepareClass(std::string name, std::set<std::string>& visiting) {
        auto& ci = classes[name];
        if (ci.prepared) return;
        curLine = ci.decl->location.line;
        if (visiting.count(name)) fail("class `" + name + "` inherits from itself");
        visiting.insert(name);
        if (!ci.parent.empty()) {
            if (!classes.count(ci.parent)) fail("class `" + name + "` extends unknown class `" + ci.parent + "`");
            if (classes[ci.parent].generic) {
                // extends Stack<int> / extends Base<T>: the parent is an instantiation.
                if (ci.decl->parentTypeArgs.empty())
                    fail("class `" + name + "` extends generic class `" + ci.parent + "`; give its type arguments (e.g. `" +
                         ci.parent + "<int>`)");
                TypeParamScope sc(typeParamStack, ci.typeArgs);
                ci.parent = parseType(ci.parent + ci.decl->parentTypeArgs).name;
            }
            prepareClass(ci.parent, visiting);
            auto& pi = classes[ci.parent];
            ci.fields = pi.fields;
            ci.types = pi.types;
            ci.fieldOwner = pi.fieldOwner;
            ci.fieldPrivate = pi.fieldPrivate;
            pi.children.push_back(name);
        }
        ci.ownStart = ci.fields.size();
        const ClassStmt* cl = ci.decl;
        TypeParamScope tpScope(typeParamStack, ci.typeArgs);
        for (size_t i = 0; i < cl->fields.size(); ++i) {
            if (ci.fieldIndex(cl->fields[i]) >= 0) continue;  // redeclared inherited field
            ci.fields.push_back(cl->fields[i]);
            std::string ann = i < cl->fieldTypes.size() ? cl->fieldTypes[i] : "";
            ci.types.push_back(ann.empty() ? Ty::unknown() : parseType(ann));
            ci.fieldOwner.push_back(name);
            ci.fieldPrivate.push_back(i < cl->fieldAccess.size() && cl->fieldAccess[i] == AccessModifier::Private);
        }
        ci.llty = llvm::StructType::create(*ctx, "class." + name);
        for (auto& t : cl->implTraits) applyTraitToClass(ci, t);
        ci.prepared = true;
        visiting.erase(name);
    }

    void prepareClasses() {
        std::set<std::string> visiting;
        std::vector<std::string> order = classOrder;  // instantiations append to classOrder
        for (auto& n : order) prepareClass(n, visiting);
    }

    // Finds `method` on `cls` or its ancestors: {defining class, function}.
    std::pair<std::string, const FunctionStmt*> findMethod(const std::string& cls, const std::string& method) {
        for (std::string c = cls; !c.empty(); c = classes[c].parent) {
            auto it = classes[c].methods.find(method);
            if (it != classes[c].methods.end()) return {c, it->second};
        }
        return {"", nullptr};
    }

    std::pair<std::string, const FunctionStmt*> findAccessor(const std::string& cls, const std::string& prop, bool setter) {
        for (std::string c = cls; !c.empty(); c = classes[c].parent) {
            auto& m = setter ? classes[c].setters : classes[c].getters;
            auto it = m.find(prop);
            if (it != m.end()) return {c, it->second};
        }
        return {"", nullptr};
    }

    bool isSubclass(const std::string& sub, const std::string& base) {
        for (std::string c = sub; !c.empty(); c = classes[c].parent)
            if (c == base) return true;
        return false;
    }

    // `cls` and every class below it.
    std::vector<std::string> classFamily(const std::string& cls) {
        std::vector<std::string> out{cls};
        std::set<std::string> seen{cls};

        for (size_t i = 0; i < out.size(); ++i) {
            std::vector<std::string> kids = classes[out[i]].children;  // copy: classes may change
            for (auto& ch : kids)
                if (seen.insert(ch).second) out.push_back(ch);
        }
        return out;
    }

    std::string commonAncestor(const std::string& a, const std::string& b) {
        for (std::string c = a; !c.empty(); c = classes[c].parent)
            if (isSubclass(b, c)) return c;
        return "";
    }

    Ty externType(const std::string& s) {
        if (s.empty() || s == "void") return Ty::voidT();
        if (s[0] == '*') {
            // `*const char` / `*char` are C strings; every other pointer is an
            // opaque `ptr` (a YEN struct passed to a `*T` parameter goes by address).
            std::string base = s.substr(1);
            if (base.rfind("const ", 0) == 0) base = base.substr(6);
            if (base.rfind("mut ", 0) == 0) base = base.substr(4);
            return base == "char" ? Ty::strT() : Ty::ptrT();
        }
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

    // Combines two inferred types, filling unknown parts: None + Some(int) is
    // Option<int>; Ok(int) + Err(string) is Result<int, string>.
    Ty merge(const Ty& a, const Ty& b) {
        if (a.k == Ty::Unknown) return b;
        if (b.k == Ty::Unknown) return a;
        if (a.k == Ty::Dyn && b.k == Ty::Struct && implementsTrait(b.name, a.name)) return a;
        if (b.k == Ty::Dyn && a.k == Ty::Struct && implementsTrait(a.name, b.name)) return b;
        if (a.k == Ty::Struct && b.k == Ty::Struct && a.name != b.name) {
            std::string tr = commonTrait(a.name, b.name);
            if (!tr.empty()) return Ty::dynT(tr);
        }
        if (a.k != b.k) {
            if (a.isNum() && b.isNum()) return unifyNumeric(a, b, false, false, false);
            return a;
        }
        switch (a.k) {
            case Ty::Int: case Ty::Float: return unifyNumeric(a, b, false, false, false);
            case Ty::Array: return Ty::arrayT(merge(*a.elem, *b.elem));
            case Ty::Option: return Ty::optionT(merge(*a.elem, *b.elem));
            case Ty::Map: return Ty::mapT(merge(*a.elem, *b.elem));
            case Ty::Chan: return Ty::chanT(merge(*a.elem, *b.elem));
            case Ty::Set: return Ty::setT(merge(*a.elem, *b.elem));
            case Ty::Result: return Ty::resultT(merge(*a.elem, *b.elem), merge(*a.err, *b.err));
            case Ty::Tuple: {
                if (a.elems.size() != b.elems.size()) return a;
                std::vector<Ty> es;
                for (size_t i = 0; i < a.elems.size(); ++i) es.push_back(merge(a.elems[i], b.elems[i]));
                return Ty::tupleT(es);
            }
            case Ty::Class: {
                std::string c = commonAncestor(a.name, b.name);
                return c.empty() ? a : Ty::classT(c);
            }
            default: return a;
        }
    }

    Ty combineReturns(const std::vector<Ty>& returns) {
        Ty result = Ty::unknown();
        bool sawValue = false, sawVoid = false;
        for (auto& r : returns) {
            if (r.k == Ty::Void) { sawVoid = true; continue; }
            sawValue = true;
            result = merge(result, r);
        }
        if (!sawValue) return sawVoid || returns.empty() ? Ty::voidT() : Ty::unknown();
        return result;
    }

    // ---- free-variable analysis (closure captures)
    std::map<const LambdaExpr*, int> lambdaIds;

    void namesIn(const Expression* e, std::set<std::string>& out) {
        if (!e) return;
        if (auto* v = dynamic_cast<const VariableExpr*>(e)) { out.insert(v->name); return; }
        if (dynamic_cast<const ThisExpr*>(e)) { out.insert("this"); return; }
        if (auto* x = dynamic_cast<const BinaryExpr*>(e)) { namesIn(x->left.get(), out); namesIn(x->right.get(), out); return; }
        if (auto* x = dynamic_cast<const UnaryExpr*>(e)) { namesIn(x->right.get(), out); return; }
        if (auto* x = dynamic_cast<const CallExpr*>(e)) {
            namesIn(x->callee.get(), out);
            for (auto& a : x->arguments) namesIn(a.get(), out);
            return;
        }
        if (auto* x = dynamic_cast<const GetExpr*>(e)) { namesIn(x->object.get(), out); return; }
        if (auto* x = dynamic_cast<const IndexExpr*>(e)) { namesIn(x->listExpr.get(), out); namesIn(x->indexExpr.get(), out); return; }
        if (auto* x = dynamic_cast<const SliceExpr*>(e)) {
            namesIn(x->object.get(), out); namesIn(x->start.get(), out); namesIn(x->end.get(), out); return;
        }
        if (auto* x = dynamic_cast<const ListExpr*>(e)) { for (auto& a : x->elements) namesIn(a.get(), out); return; }
        if (auto* x = dynamic_cast<const MapExpr*>(e)) {
            for (auto& [k, v] : x->pairs) { namesIn(k.get(), out); namesIn(v.get(), out); }
            return;
        }
        if (auto* x = dynamic_cast<const TernaryExpr*>(e)) {
            namesIn(x->condition.get(), out); namesIn(x->thenExpr.get(), out); namesIn(x->elseExpr.get(), out); return;
        }
        if (auto* x = dynamic_cast<const CastExpr*>(e)) { namesIn(x->expression.get(), out); return; }
        if (auto* x = dynamic_cast<const InterpolatedStringExpr*>(e)) {
            for (auto& part : interpParts(x)) namesIn(part.second.get(), out);
            return;
        }
        if (auto* x = dynamic_cast<const LambdaExpr*>(e)) {
            std::set<std::string> inner;
            namesIn(x->body.get(), inner);
            namesInStmt(x->blockBody.get(), inner);
            for (auto& p : x->parameters) inner.erase(p);
            out.insert(inner.begin(), inner.end());
            return;
        }
        if (auto* x = dynamic_cast<const PipeExpr*>(e)) { namesIn(x->value.get(), out); namesIn(x->function.get(), out); return; }
        if (auto* x = dynamic_cast<const NullCoalesceExpr*>(e)) { namesIn(x->left.get(), out); namesIn(x->right.get(), out); return; }
        if (auto* x = dynamic_cast<const TryExpr*>(e)) { namesIn(x->expression.get(), out); return; }
        if (auto* x = dynamic_cast<const ChainedComparisonExpr*>(e)) { for (auto& o : x->operands) namesIn(o.get(), out); return; }
        if (auto* x = dynamic_cast<const RangeExpr*>(e)) { namesIn(x->start.get(), out); namesIn(x->end.get(), out); return; }
        if (auto* x = dynamic_cast<const SpreadExpr*>(e)) { namesIn(x->expression.get(), out); return; }
    }

    void namesInStmt(const Statement* s, std::set<std::string>& out) {
        if (!s) return;
        if (auto* x = dynamic_cast<const BlockStmt*>(s)) { for (auto& st : x->statements) namesInStmt(st.get(), out); return; }
        if (auto* x = dynamic_cast<const PrintStmt*>(s)) { namesIn(x->expression.get(), out); return; }
        if (auto* x = dynamic_cast<const LetStmt*>(s)) { namesIn(x->expression.get(), out); return; }
        if (auto* x = dynamic_cast<const ConstStmt*>(s)) { namesIn(x->expression.get(), out); return; }
        if (auto* x = dynamic_cast<const AssignStmt*>(s)) { out.insert(x->name); namesIn(x->expression.get(), out); return; }
        if (auto* x = dynamic_cast<const CompoundAssignStmt*>(s)) { out.insert(x->name); namesIn(x->expression.get(), out); return; }
        if (auto* x = dynamic_cast<const IncrementStmt*>(s)) { out.insert(x->name); return; }
        if (auto* x = dynamic_cast<const SetStmt*>(s)) { namesIn(x->object.get(), out); namesIn(x->value.get(), out); return; }
        if (auto* x = dynamic_cast<const IndexAssignStmt*>(s)) {
            namesIn(x->listExpr.get(), out); namesIn(x->indexExpr.get(), out); namesIn(x->valueExpr.get(), out); return;
        }
        if (auto* x = dynamic_cast<const IfStmt*>(s)) {
            namesIn(x->condition.get(), out); namesInStmt(x->thenBranch.get(), out); namesInStmt(x->elseBranch.get(), out); return;
        }
        if (auto* x = dynamic_cast<const WhileStmt*>(s)) { namesIn(x->condition.get(), out); namesInStmt(x->body.get(), out); return; }
        if (auto* x = dynamic_cast<const DoWhileStmt*>(s)) { namesIn(x->condition.get(), out); namesInStmt(x->body.get(), out); return; }
        if (auto* x = dynamic_cast<const LoopStmt*>(s)) { namesInStmt(x->body.get(), out); return; }
        if (auto* x = dynamic_cast<const ForStmt*>(s)) { namesIn(x->iterable.get(), out); namesInStmt(x->body.get(), out); return; }
        if (auto* x = dynamic_cast<const RepeatStmt*>(s)) { namesIn(x->count.get(), out); namesInStmt(x->body.get(), out); return; }
        if (auto* x = dynamic_cast<const ReturnStmt*>(s)) { namesIn(x->value.get(), out); return; }
        if (auto* x = dynamic_cast<const ExpressionStmt*>(s)) { namesIn(x->expression.get(), out); return; }
        if (auto* x = dynamic_cast<const MatchStmt*>(s)) {
            namesIn(x->expr.get(), out);
            for (auto& arm : x->arms) {
                if (auto* g = dynamic_cast<const GuardedPattern*>(arm.pattern.get())) namesIn(g->guard.get(), out);
                namesInStmt(arm.body.get(), out);
            }
            return;
        }
        if (auto* x = dynamic_cast<const SwitchStmt*>(s)) {
            namesIn(x->expr.get(), out);
            for (auto& [v, b] : x->cases) { namesIn(v.get(), out); namesInStmt(b.get(), out); }
            namesInStmt(x->defaultCase.get(), out);
            return;
        }
        if (auto* x = dynamic_cast<const DeferStmt*>(s)) { namesInStmt(x->statement.get(), out); return; }
        if (auto* x = dynamic_cast<const AssertStmt*>(s)) { namesIn(x->condition.get(), out); return; }
        if (auto* x = dynamic_cast<const ThrowStmt*>(s)) { namesIn(x->expression.get(), out); return; }
        if (auto* x = dynamic_cast<const SelectStmt*>(s)) {
            for (auto& a : x->arms) {
                namesIn(a.channel.get(), out);
                namesIn(a.value.get(), out);
                namesInStmt(a.body.get(), out);
            }
            return;
        }
    }

    // Closure type for `lam` given a lookup of local variable types.
    Ty closureType(const LambdaExpr* lam, const std::function<Ty(const std::string&)>& localType) {
        std::set<std::string> names;
        namesIn(lam->body.get(), names);
        namesInStmt(lam->blockBody.get(), names);
        for (auto& p : lam->parameters) names.erase(p);
        auto info = std::make_shared<ClosureInfo>();
        info->lam = lam;
        auto id = lambdaIds.find(lam);
        if (id == lambdaIds.end()) id = lambdaIds.emplace(lam, (int)lambdaIds.size()).first;
        info->id = id->second;
        for (auto& n : names) {
            Ty t = localType(n);
            if (n == "this" && t.k != Ty::Unknown) fail("`this` cannot be used inside a lambda yet");
            if (t.k == Ty::Unknown) continue;  // global, function or undefined name
            info->names.push_back(n);
            info->types.push_back(t);
        }
        Ty t;
        t.k = Ty::Closure;
        t.clo = info;
        return t;
    }

    Ty lookupEnvLocal(Env& env, const std::string& name) {
        if (name == "this") return env.hasThis ? thisTypeOf(env.structName) : Ty::unknown();
        for (auto it = env.scopes.rbegin(); it != env.scopes.rend(); ++it) {
            auto f = it->find(name);
            if (f != it->end()) return f->second;
        }
        return Ty::unknown();
    }

    // Return type of calling a closure / function value with these arguments.
    Ty callResultType(const Ty& f, const std::vector<Ty>& args) {
        if (f.k == Ty::Func) return *f.elem;
        if (f.k == Ty::FnRef) return inferInstanceReturn(f.fn, "", false, args, nullptr);
        if (f.k == Ty::Closure) return inferLambdaReturn(f, args);
        return Ty::unknown();
    }

    std::string lambdaKey(const Ty& clo, const std::vector<Ty>& args) {
        std::string k = clo.str() + "(";
        for (size_t i = 0; i < args.size(); ++i) k += (i ? "," : "") + args[i].str();
        return k + ")";
    }

    Ty inferLambdaReturn(const Ty& clo, const std::vector<Ty>& args) {
        const LambdaExpr* lam = clo.clo->lam;
        if (args.size() != lam->parameters.size()) return Ty::unknown();
        for (auto& a : args) if (!a.known()) return Ty::unknown();
        std::string key = lambdaKey(clo, args);
        auto inst = instances.find(key);
        if (inst != instances.end()) return inst->second.ret;
        auto rc = retCache.find(key);
        if (rc != retCache.end()) return rc->second;
        if (inferring.count(key)) return Ty::unknown();
        inferring.insert(key);
        Env env;
        env.scopes.emplace_back();
        for (size_t i = 0; i < clo.clo->names.size(); ++i) env.scopes.back()[clo.clo->names[i]] = clo.clo->types[i];
        for (size_t i = 0; i < args.size(); ++i) env.scopes.back()[lam->parameters[i]] = args[i];
        int savedLine = curLine;
        Ty result;
        if (lam->body) {
            result = inferExpr(lam->body.get(), env);
            for (auto& r : env.returns) result = merge(result, r);  // from `?` inside the body
        } else {
            inferStmt(lam->blockBody.get(), env);
            result = combineReturns(env.returns);
        }
        curLine = savedLine;
        inferring.erase(key);
        if (result.known() || result.k == Ty::Void) retCache[key] = result;
        return result;
    }

    Ty inferExpr(const Expression* e, Env& env) {
        if (!e) return Ty::voidT();
        if (auto* n = dynamic_cast<const NumberExpr*>(e)) return n->isInteger ? Ty::intT() : Ty::floatT();
        if (auto* l = dynamic_cast<const LiteralExpr*>(e)) {
            if (l->value.holds_alternative<int>()) return Ty::intT();
            if (l->value.holds_alternative<double>()) return Ty::floatT();
            if (l->value.holds_alternative<bool>()) return Ty::boolT();
            if (l->value.holds_alternative<std::string>()) return Ty::strT();
            return Ty::optionT(Ty::unknown());  // None
        }
        if (dynamic_cast<const BoolExpr*>(e)) return Ty::boolT();
        if (auto* tu = dynamic_cast<const TupleExpr*>(e)) {
            std::vector<Ty> ts;
            for (auto& el : tu->elements) ts.push_back(inferExpr(el.get(), env));
            return Ty::tupleT(ts);
        }
        if (auto* lam = dynamic_cast<const LambdaExpr*>(e))
            return closureType(lam, [&](const std::string& n) { return lookupEnvLocal(env, n); });
        if (auto* tr = dynamic_cast<const TryExpr*>(e)) {
            Ty t = inferExpr(tr->expression.get(), env);
            if (t.k == Ty::Option) { env.returns.push_back(Ty::optionT(Ty::unknown())); return *t.elem; }
            if (t.k == Ty::Result) { env.returns.push_back(Ty::resultT(Ty::unknown(), *t.err)); return *t.elem; }
            return Ty::unknown();
        }
        if (auto* nc = dynamic_cast<const NullCoalesceExpr*>(e)) {
            if (isNoneLiteral(nc->left.get())) return inferExpr(nc->right.get(), env);
            Ty t = inferExpr(nc->left.get(), env);
            if (t.k == Ty::Option || t.k == Ty::Result) return merge(*t.elem, inferExpr(nc->right.get(), env));
            return t;
        }
        if (auto* mp = dynamic_cast<const MapExpr*>(e)) {
            Ty v = Ty::unknown();
            for (auto& [k, val] : mp->pairs) v = merge(v, inferExpr(val.get(), env));
            return v.k == Ty::Unknown ? Ty::unknown() : Ty::mapT(v);
        }
        if (dynamic_cast<const InterpolatedStringExpr*>(e)) return Ty::strT();
        if (dynamic_cast<const InputExpr*>(e)) return Ty::strT();
        if (auto* v = dynamic_cast<const VariableExpr*>(e)) {
            Ty t = lookupEnv(env, v->name);
            if (t.k == Ty::Unknown && functions.count(v->name)) return Ty::fnRefT(functions[v->name]);
            return t;
        }
        if (dynamic_cast<const ThisExpr*>(e)) return env.hasThis ? thisTypeOf(env.structName) : Ty::unknown();
        if (dynamic_cast<const IsExpr*>(e)) return Ty::boolT();
        if (auto* bin = dynamic_cast<const BinaryExpr*>(e)) {
            Ty l = inferExpr(bin->left.get(), env);
            Ty r = inferExpr(bin->right.get(), env);
            std::string owner;
            if (const FunctionStmt* uo = userOperator(l, bin->op, owner)) {
                if (bin->op == BinaryOp::Equal || bin->op == BinaryOp::NotEqual) return Ty::boolT();
                return inferInstanceReturn(uo, owner, true, {r}, nullptr);
            }
            switch (bin->op) {
                case BinaryOp::Equal: case BinaryOp::NotEqual: case BinaryOp::Less:
                case BinaryOp::LessEqual: case BinaryOp::Greater: case BinaryOp::GreaterEqual:
                case BinaryOp::And: case BinaryOp::Or: case BinaryOp::In: case BinaryOp::NotIn:
                    return Ty::boolT();
                case BinaryOp::Add:
                    if (l.k == Ty::Str || r.k == Ty::Str) return Ty::strT();
                    if (l.k == Ty::Array || r.k == Ty::Array) return merge(l, r);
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
            if (a.isNum() && c.isNum())
                return unifyNumeric(a, c, isIntLiteral(t->thenExpr.get()), isIntLiteral(t->elseExpr.get()), false);
            return merge(a, c);
        }
        if (auto* c = dynamic_cast<const CastExpr*>(e)) return parseType(c->targetType);
        if (auto* li = dynamic_cast<const ListExpr*>(e)) {
            Ty el = Ty::unknown();
            for (size_t i = 0; i < li->elements.size(); ++i) {
                Ty t;
                if (auto* sp = dynamic_cast<const SpreadExpr*>(li->elements[i].get())) {
                    Ty st = inferExpr(sp->expression.get(), env);
                    t = st.k == Ty::Array ? *st.elem : Ty::unknown();
                } else {
                    t = inferExpr(li->elements[i].get(), env);
                }
                if (el.isNum() && t.isNum()) el = unifyNumeric(el, t, false, isIntLiteral(li->elements[i].get()), false);
                else el = merge(el, t);
            }
            return el.known() ? Ty::arrayT(el) : Ty::unknown();
        }
        if (auto* ix = dynamic_cast<const IndexExpr*>(e)) {
            Ty o = inferExpr(ix->listExpr.get(), env);
            if (o.k == Ty::Array || o.k == Ty::Map) return *o.elem;
            if (o.k == Ty::Str) return Ty::strT();
            if (o.k == Ty::Tuple && isIntLiteral(ix->indexExpr.get())) {  // t[0] on a tuple
                int64_t i = intLiteralValue(ix->indexExpr.get());
                return i >= 0 && i < (int64_t)o.elems.size() ? o.elems[(size_t)i] : Ty::unknown();
            }
            return Ty::unknown();
        }
        if (auto* sl = dynamic_cast<const SliceExpr*>(e)) return inferExpr(sl->object.get(), env);
        if (auto* g = dynamic_cast<const GetExpr*>(e)) {
            if (auto* ov = dynamic_cast<const VariableExpr*>(g->object.get())) {
                if (enums.count(ov->name) && !lookupEnv(env, ov->name).known()) {
                    std::string en = enumCtorName(ov->name, g->name, nullptr, {}, nullptr, false);
                    return en.empty() ? Ty::unknown() : Ty::enumT(en);
                }
            }
            Ty o = inferExpr(g->object.get(), env);
            if (o.k == Ty::Tuple) {
                if (g->name.empty() || !std::isdigit((unsigned char)g->name[0])) return Ty::unknown();
                size_t i = std::stoul(g->name);
                return i < o.elems.size() ? o.elems[i] : Ty::unknown();
            }
            if (o.k == Ty::Enum && enums[o.name].hasData) {
                auto& ei = enums[o.name];
                for (size_t v = 0; v < ei.fieldNames.size(); ++v)
                    for (size_t f = 0; f < ei.fieldNames[v].size(); ++f)
                        if (ei.fieldNames[v][f] == g->name && v < ei.fieldTypes.size()) return ei.fieldTypes[v][f];
            }
            if (o.k == Ty::Struct) {
                auto& si = structInfo(o.name);
                int idx = si.fieldIndex(g->name);
                if (idx >= 0) return si.types[idx];
            }
            if (o.k == Ty::Class) {
                if (classes[o.name].fieldIndex(g->name) >= 0) return classFieldType(o.name, g->name, &env);
                auto acc = findAccessor(o.name, g->name, false);
                if (acc.second) return inferInstanceReturn(acc.second, acc.first, true, {}, nullptr);
            }
            if (o.k == Ty::Unknown) {
                if (auto* ov = dynamic_cast<const VariableExpr*>(g->object.get())) {
                    auto st = globalTypes.find(ov->name + "." + g->name);  // static field
                    if (classes.count(ov->name) && st != globalTypes.end()) return st->second;
                }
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
            Ty local = lookupEnv(env, v->name);
            std::vector<Ty> args;
            for (auto& a : c->arguments) args.push_back(inferExpr(a.get(), env));
            if (local.isCallable()) return callResultType(local, args);
            if (local.k == Ty::Unknown && !functions.count(v->name)) {
                if (v->name == "chan") return chanCtorType(c, nullptr);
                if (isHttpFn(v->name)) return httpType(v->name);
                if (isSetFn(v->name)) return setFnType(v->name, args);
                if (v->name == "json_parse" || v->name == "json_from_string") {
                    Ty t = jsonParseTarget(c, nullptr);
                    return t.known() ? Ty::resultT(t, Ty::strT()) : Ty::unknown();
                }
                if (structs.count(v->name)) {
                    std::string sn = ctorStruct(v->name, c, args, nullptr, false);
                    return sn.empty() ? Ty::unknown() : Ty::structT(sn);
                }
                if (classes.count(v->name)) {
                    bool allKnown = true;
                    for (auto& a : args) allKnown = allKnown && a.known();
                    std::string cn = v->name;
                    if (classes[cn].generic) {
                        if (!allKnown) return Ty::unknown();
                        cn = classCtorName(cn, c, args, nullptr, false);
                        if (cn.empty()) return Ty::unknown();
                    }
                    if (allKnown) fixClass(cn, &args);
                    return Ty::classT(cn);
                }
                Ty a0 = args.empty() ? Ty::unknown() : args[0];
                if (v->name == "Some") return Ty::optionT(a0);
                if (v->name == "Ok") return Ty::resultT(a0, Ty::unknown());
                if (v->name == "Err") return Ty::resultT(Ty::unknown(), a0);
            }
            return inferCallNamed(v->name, args, c, env);
        }
        if (auto* g = dynamic_cast<const GetExpr*>(c->callee.get())) {
            std::vector<Ty> args;
            for (auto& a : c->arguments) args.push_back(inferExpr(a.get(), env));
            if (auto* ov = dynamic_cast<const VariableExpr*>(g->object.get())) {
                if (enums.count(ov->name) && !lookupEnv(env, ov->name).known()) {
                    std::string en = enumCtorName(ov->name, g->name, c, args, nullptr, false);
                    return en.empty() ? Ty::unknown() : Ty::enumT(en);
                }
            }
            // Static method: Type.method()
            if (auto* ov = dynamic_cast<const VariableExpr*>(g->object.get())) {
                if (classes.count(ov->name) && !lookupEnv(env, ov->name).known()) {
                    auto& ci = classes[ov->name];
                    auto sm = ci.statics.find(g->name);
                    if (sm == ci.statics.end()) return Ty::unknown();
                    return inferInstanceReturn(sm->second, ov->name, false, args, c);
                }
                if (structs.count(ov->name) && !lookupEnv(env, ov->name).known()) {
                    auto& si = structs[ov->name];
                    auto m = si.methods.find(g->name);
                    if (m == si.methods.end()) return Ty::unknown();
                    return inferInstanceReturn(m->second, ov->name, false, args, c);
                }
            }
            Ty o = inferExpr(g->object.get(), env);
            if (o.k == Ty::Dyn) return dynMethodType(o, g->name, args, c);
            if (o.k == Ty::Enum && enums.count(o.name)) {
                auto& ei = enums[o.name];
                auto m = ei.methods.find(g->name);
                if (m != ei.methods.end()) return inferInstanceReturn(m->second, o.name, true, args, c);
            }
            if (o.k == Ty::Struct) {
                auto& si = structInfo(o.name);
                auto m = si.methods.find(g->name);
                if (m == si.methods.end()) {
                    int fi = si.fieldIndex(g->name);
                    if (fi >= 0 && si.types[fi].isCallable()) return callResultType(si.types[fi], args);
                    return Ty::unknown();
                }
                return inferInstanceReturn(m->second, o.name, true, args, c);
            }
            if (o.k == Ty::Class) {
                auto m = findMethod(o.name, g->name);
                if (!m.second) {
                    Ty ft = classFieldType(o.name, g->name, &env);
                    if (ft.isCallable()) return callResultType(ft, args);
                }
                if (m.second && m.second->body) return inferInstanceReturn(m.second, m.first, true, args, c);
                if (m.second) {  // abstract: use the first implementation below
                    for (auto& sub : classFamily(o.name)) {
                        auto impl = findMethod(sub, g->name);
                        if (impl.second && impl.second->body)
                            return inferInstanceReturn(impl.second, impl.first, true, args, c);
                    }
                }
                if (g->name == "clone") return o;
                return Ty::unknown();
            }
            return builtinMethodType(o, g->name, args);
        }
        if (auto* sup = dynamic_cast<const SuperExpr*>(c->callee.get())) {
            std::vector<Ty> args;
            for (auto& a : c->arguments) args.push_back(inferExpr(a.get(), env));
            if (!classes.count(env.structName)) return Ty::unknown();
            const std::string& parent = classes[env.structName].parent;
            if (parent.empty()) return Ty::unknown();
            bool allKnown = true;
            for (auto& a : args) allKnown = allKnown && a.known();
            if (sup->methodName == "init" && allKnown) fixClass(parent, &args);
            auto m = findMethod(parent, sup->methodName);
            if (!m.second || !m.second->body) return Ty::unknown();
            return inferInstanceReturn(m.second, m.first, true, args, c);
        }
        Ty f = inferExpr(c->callee.get(), env);
        if (f.isCallable()) {
            std::vector<Ty> args;
            for (auto& a : c->arguments) args.push_back(inferExpr(a.get(), env));
            return callResultType(f, args);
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
        auto targs = typeArgsFor(fn, structName, args);
        if (!typeParamsBound(fn, targs)) return Ty::unknown();
        TypeParamScope tpScope(typeParamStack, targs);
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
        Ty result = combineReturns(env.returns);
        if (result.known() || result.k == Ty::Void) retCache[key] = result;
        return result;
    }

    void inferStmt(const Statement* s, Env& env) {
        if (!s) return;
        if (auto* st = dynamic_cast<const SetStmt*>(s)) {
            if (env.fieldAssigns && dynamic_cast<const ThisExpr*>(st->object.get())) {
                auto* key = dynamic_cast<const LiteralExpr*>(st->index.get());
                if (key && key->value.holds_alternative<std::string>()) {
                    auto& slot = (*env.fieldAssigns)[key->value.get<std::string>()];
                    slot = merge(slot, inferExpr(st->value.get(), env));
                }
            }
            return;
        }
        if (auto* es = dynamic_cast<const ExpressionStmt*>(s)) {
            inferExpr(es->expression.get(), env);  // e.g. super.init(...) fixes the parent layout
            return;
        }
        if (auto* bl = dynamic_cast<const BlockStmt*>(s)) {
            env.scopes.emplace_back();
            for (size_t i = 0; i < bl->statements.size(); ++i) {
                inferStmt(bl->statements[i].get(), env);
                auto* l = dynamic_cast<const LetStmt*>(bl->statements[i].get());
                if (l && !l->typeAnnotation) {
                    Ty t = literalShape(l->expression.get(), env.scopes.back()[l->name]);
                    if (incompleteType(t))
                        env.scopes.back()[l->name] = refineFromUses(l->name, t, restOf(bl->statements, i + 1), env);
                }
            }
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
        } else if (auto* fd = dynamic_cast<const ForDestructureStmt*>(s)) {
            env.scopes.emplace_back();
            Ty it = inferExpr(fd->iterable.get(), env);
            Ty et = it.k == Ty::Map ? Ty::tupleT({Ty::strT(), *it.elem}) : forVarType(fd->iterable.get(), env);
            auto ts = destructTypes(et, fd->vars.size(), false);
            for (size_t i = 0; i < fd->vars.size() && i < ts.size(); ++i) env.scopes.back()[fd->vars[i]] = ts[i];
            inferStmt(fd->body.get(), env);
            env.scopes.pop_back();
        } else if (auto* dl = dynamic_cast<const DestructureLetStmt*>(s)) {
            auto ts = destructTypes(inferExpr(dl->expression.get(), env), dl->names.size(), false);
            for (size_t i = 0; i < dl->names.size() && i < ts.size(); ++i) env.scopes.back()[dl->names[i]] = ts[i];
        } else if (auto* od = dynamic_cast<const ObjectDestructureLetStmt*>(s)) {
            Ty t = inferExpr(od->expression.get(), env);
            for (auto& f : od->fieldNames) {
                Ty ft = Ty::unknown();
                if (t.k == Ty::Struct) {
                    auto& si = structInfo(t.name);
                    int i = si.fieldIndex(f);
                    if (i >= 0) ft = si.types[i];
                } else if (t.k == Ty::Class) {
                    ft = classFieldType(t.name, f, &env);
                }
                env.scopes.back()[f] = ft;
            }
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
        } else if (auto* sel = dynamic_cast<const SelectStmt*>(s)) {
            for (auto& a : sel->arms) {
                env.scopes.emplace_back();
                if (a.kind == SelectArm::Recv && !a.binding.empty()) {
                    Ty ct = inferExpr(a.channel.get(), env);
                    if (ct.k == Ty::Chan) env.scopes.back()[a.binding] = *ct.elem;
                }
                inferStmt(a.body.get(), env);
                env.scopes.pop_back();
            }
        }
    }

    void bindPatternTypes(const Pattern* p, const Ty& subj, Env& env) {
        if (auto* v = dynamic_cast<const VariablePattern*>(p)) env.scopes.back()[v->name] = subj;
        else if (auto* g = dynamic_cast<const GuardedPattern*>(p)) bindPatternTypes(g->pattern.get(), subj, env);
        else if (auto* vp = dynamic_cast<const VariantPattern*>(p)) {
            std::vector<Ty> fields = variantFieldTypes(vp, subj);
            for (size_t i = 0; i < vp->args.size() && i < fields.size(); ++i)
                bindPatternTypes(vp->args[i].get(), fields[i], env);
        } else if (auto* sp = dynamic_cast<const StructPattern*>(p)) {
            if (subj.k == Ty::Struct) {
                auto& si = structInfo(subj.name);
                for (auto& [f, sub] : sp->fields) {
                    int idx = si.fieldIndex(f);
                    if (idx >= 0) bindPatternTypes(sub.get(), si.types[idx], env);
                }
            }
        }
    }

    // Payload types a variant pattern destructures (empty if none / mismatch).
    std::vector<Ty> variantFieldTypes(const VariantPattern* vp, const Ty& subj) {
        if (vp->enumName.empty()) {
            if (subj.k == Ty::Option && vp->variant == "Some") return {*subj.elem};
            if (subj.k == Ty::Result && vp->variant == "Ok") return {*subj.elem};
            if (subj.k == Ty::Result && vp->variant == "Err") return {*subj.err};
            return {};
        }
        auto it = enums.find(patternEnum(vp->enumName, subj));
        if (it == enums.end() || !it->second.hasData) return {};
        int idx = it->second.variantIndex(vp->variant);
        if (idx < 0 || idx >= (int)it->second.fieldTypes.size()) return {};
        return it->second.fieldTypes[idx];
    }

    // Element types bound by `let (a, b) = v` / `let [a, b] = v`.
    std::vector<Ty> destructTypes(const Ty& t, size_t n, bool strict) {
        if (t.k == Ty::Tuple) {
            if (n > t.elems.size()) {
                if (strict) fail("cannot destructure " + std::to_string(n) + " names from `" + t.str() + "`");
                return {};
            }
            return std::vector<Ty>(t.elems.begin(), t.elems.begin() + (long)n);
        }
        if (t.k == Ty::Array) return std::vector<Ty>(n, *t.elem);
        if (strict) fail("cannot destructure a value of type `" + t.str() + "` (needs a tuple or an array)");
        return {};
    }

    // Binds `names` to the elements of a tuple or (bounds-checked) array.
    // A destructured name: a global at the top level of main, a local elsewhere.
    void bindName(const std::string& name, const TV& v, bool mut) {
        if (cur->isMain && cur->scopes.size() == 1) {
            auto g = globals.find(name);
            if (g != globals.end()) {
                storeReplacing(g->second.gv, implicitConvert(v, g->second.t, "`" + name + "`"));
                return;
            }
        }
        defineLocal(name, v, mut);
    }

    void bindDestructure(const std::vector<std::string>& names, const TV& v, bool mut) {
        auto ts = destructTypes(v.t, names.size(), true);
        for (size_t i = 0; i < names.size(); ++i) {
            if (names[i] == "_") continue;
            if (v.t.k == Ty::Tuple) {
                bindName(names[i], TV(b->CreateExtractValue(v.v, {(unsigned)i}), ts[i]), mut);
            } else {
                llvm::Value* p = elemPtr(v, ci64((int64_t)i));
                bindName(names[i], TV(b->CreateLoad(llType(ts[i]), p), ts[i]), mut);
            }
        }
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
        if (t.k == Ty::Array || t.k == Ty::Chan || t.k == Ty::Set) return *t.elem;
        if (t.k == Ty::Str || t.k == Ty::Map) return Ty::strT();
        return Ty::unknown();
    }

    // ---- builtin result types (must match emitBuiltin)
    // Function-call forms that are the same as a method on the first argument.
    static const std::map<std::string, std::string>& methodForms() {
        static const std::map<std::string, std::string> m = {
            {"map", "map"}, {"filter", "filter"}, {"reduce", "reduce"}, {"foreach", "each"},
            {"find", "find"}, {"any", "any"}, {"all", "all"}, {"sort_by", "sort_by"}, {"flat_map", "flat_map"},
            {"take", "take"}, {"drop", "drop"}, {"count", "count"}, {"map_keys", "keys"},
            {"map_values", "values"}, {"map_has", "has"}, {"map_remove", "remove"}, {"map_size", "len"},
            {"map_set", "set"}, {"map_get", "get_or"}, {"enumerate", "enumerate"}, {"zip", "zip"},
        };
        return m;
    }

    Ty builtinType(const std::string& name, const std::vector<Ty>& a) {
        auto arg = [&](size_t i) { return i < a.size() ? a[i] : Ty::unknown(); };
        auto mf = methodForms().find(name);
        if (mf != methodForms().end() && !a.empty() && (a[0].k == Ty::Array || a[0].k == Ty::Map))
            return builtinMethodType(a[0], mf->second, std::vector<Ty>(a.begin() + 1, a.end()));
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
        if (name == "exit" || name == "panic" || name == "time_sleep" || name == "sleep" || name == "wait_all" ||
            name == "mem_free" || name.rfind("mem_set_", 0) == 0)
            return Ty::voidT();
        if (name == "null_ptr" || name == "mem_alloc") return Ty::ptrT();
        if (name == "atomic") return Ty::atomicT();
        if (name == "mutex") return Ty::mutexT();
        if (auto sf = stdFns().find(name); sf != stdFns().end()) return stdRetType(sf->second.ret);
        if (name == "socket_accept") return Ty::tupleT({Ty::intT(), Ty::strT()});
        if (name.rfind("color_", 0) == 0) return Ty::strT();
        if (name == "test_describe" || name == "test_it" || name == "test_reset") return Ty::voidT();
        if (name == "test_summary") return Ty::mapT(Ty::intT());
        if (name.rfind("test_assert_", 0) == 0) return Ty::boolT();
        if (name == "csv_parse_header") return Ty::arrayT(Ty::mapT(Ty::strT()));
        if (name == "socket_recv_from") return Ty::tupleT({Ty::strT(), Ty::strT()});
        if (name.rfind("datetime_", 0) == 0 && name != "datetime_now" && name != "datetime_format" &&
            name != "datetime_parse" && name != "datetime_add" && name != "datetime_diff") return Ty::intT();
        if (name == "json_to_string" || name == "json_stringify") return Ty::strT();
        if (name == "is_null") return Ty::boolT();
        if (name.rfind("mem_get_", 0) == 0) return memType(name.substr(8));
        if (name == "os_args" || name == "args") return Ty::arrayT(Ty::strT());
        if (arg(0).k == Ty::Chan) return chanBuiltinType(name, arg(0));
        return Ty::unknown();
    }

    // ======================================================================
    // JSON: encoders and decoders generated per type (like serde)
    // ======================================================================
    // Emits the body of a fresh internal function in its own context.
    llvm::Function* freshFn(const std::string& name, llvm::FunctionType* ft,
                            const std::function<void(llvm::Function*)>& body) {
        auto* f = llvm::Function::Create(ft, llvm::Function::InternalLinkage, name, mod.get());
        auto saved = saveBuilder();
        FnCtx* savedCtx = cur;
        FnCtx fc;
        fc.fn = f;
        fc.ret = Ty::voidT();
        fc.displayName = name;
        cur = &fc;
        TypeParamScope tp(typeParamStack, {});
        b->SetInsertPoint(llvm::BasicBlock::Create(*ctx, "entry", f));
        pushScope();
        body(f);
        cur = savedCtx;
        restoreBuilder(saved);
        return f;
    }

    std::map<std::string, llvm::Function*> jsonEncFns, jsonDecFns;

    // A fresh (+1) JSON text for `v`.
    TV jsonEncode(const TV& v) {
        std::string key = v.t.str();
        auto it = jsonEncFns.find(key);
        llvm::Function* f;
        if (it != jsonEncFns.end()) {
            f = it->second;
        } else {
            jsonCheck(v.t, "json_to_string");
            auto* ft = llvm::FunctionType::get(ptrTy(), {llType(v.t)}, false);
            Ty t = v.t;
            f = freshFn("yen.json.enc." + key, ft, [&](llvm::Function* fn) {
                jsonEncFns[key] = fn;
                TV r = take(jsonEncodeBody(TV(fn->getArg(0), t)));
                flushTemps(0);
                popScope();
                b->CreateRet(r.v);
            });
        }
        return own(TV(b->CreateCall(f, {v.v}), Ty::strT()));
    }

    void jsonCheck(const Ty& t, const std::string& what) {
        switch (t.k) {
            case Ty::Str: case Ty::Int: case Ty::Float: case Ty::Bool: return;
            case Ty::Array: case Ty::Option: case Ty::Map: return jsonCheck(*t.elem, what);
            case Ty::Tuple: for (auto& e : t.elems) jsonCheck(e, what); return;
            case Ty::Struct: for (auto& ft : structInfo(t.name).types) jsonCheck(ft, what); return;
            case Ty::Enum: if (!enums[t.name].hasData) return; break;
            default: break;
        }
        fail("`" + what + "` does not support values of type `" + t.str() +
             "` (numbers, bools, strings, arrays, maps, structs, tuples, Option and simple enums)");
    }

    // Builds "<open>e1,e2,...<close>" from parts produced in a loop.
    TV jsonList(const std::string& open, const std::string& close, llvm::Value* acc) {
        return cat(own(TV(b->CreateLoad(ptrTy(), acc), Ty::strT())), lit(close));
    }

    TV jsonEncodeBody(const TV& v) {
        switch (v.t.k) {
            case Ty::Str: return own(TV(call("yen_json_quote", ptrTy(), {ptrTy()}, {v.v}), Ty::strT()));
            case Ty::Bool:
                return TV(b->CreateSelect(v.v, strConst("true"), strConst("false")), Ty::strT());
            case Ty::Int: return toStr(v);
            case Ty::Float:
                return own(TV(call("yen_json_number", ptrTy(), {f64()}, {b->CreateFPExt(v.v, f64())}), Ty::strT()));
            case Ty::Enum: {  // the variant name, without the enum prefix
                TV full = toStr(v);
                llvm::Value* dot = call("strrchr", ptrTy(), {ptrTy(), i32()}, {full.v, b->getInt32('.')});
                llvm::Value* name = b->CreateSelect(b->CreateIsNull(dot), full.v, b->CreateGEP(i8(), dot, ci64(1)));
                return own(TV(call("yen_json_quote", ptrTy(), {ptrTy()}, {name}), Ty::strT()));
            }
            case Ty::Option: {
                llvm::Value* slot = entryAlloca(ptrTy(), "json.opt");
                auto* someBB = newBB("json.some");
                auto* noneBB = newBB("json.none");
                auto* endBB = newBB("json.end");
                b->CreateCondBr(isGood(v), someBB, noneBB);
                b->SetInsertPoint(someBB);
                size_t mark = cur->temps.size();
                b->CreateStore(take(jsonEncode(payload(v))).v, slot);
                flushTemps(mark);
                b->CreateBr(endBB);
                b->SetInsertPoint(noneBB);
                b->CreateStore(strConst("null"), slot);
                b->CreateBr(endBB);
                b->SetInsertPoint(endBB);
                return own(TV(b->CreateLoad(ptrTy(), slot), Ty::strT()));
            }
            case Ty::Array: {
                llvm::Value* acc = entryAlloca(ptrTy(), "json.arr");
                b->CreateStore(strConst("["), acc);
                forEachElement(v, [&](llvm::Value* idx, const TV& el) {
                    TV sep(b->CreateSelect(b->CreateICmpEQ(idx, ci64(0)), strConst(""), strConst(",")), Ty::strT());
                    TV curAcc(b->CreateLoad(ptrTy(), acc), Ty::strT());
                    storeReplacing(acc, cat(cat(curAcc, sep), jsonEncode(el)));
                });
                return jsonList("[", "]", acc);
            }
            case Ty::Map: {
                TV keys = own(TV(call("yen_map_keys", ptrTy(), {ptrTy()}, {v.v}), Ty::arrayT(Ty::strT())));
                TV vals = own(TV(call("yen_map_values", ptrTy(), {ptrTy(), ptrTy()}, {v.v, retainSlotOrNull(*v.t.elem)}),
                                 Ty::arrayT(*v.t.elem)));
                llvm::Value* acc = entryAlloca(ptrTy(), "json.map");
                b->CreateStore(strConst("{"), acc);
                forEachElement(keys, [&](llvm::Value* idx, const TV& k) {
                    TV sep(b->CreateSelect(b->CreateICmpEQ(idx, ci64(0)), strConst(""), strConst(",")), Ty::strT());
                    TV curAcc(b->CreateLoad(ptrTy(), acc), Ty::strT());
                    llvm::Value* vp = b->CreateInBoundsGEP(llType(*v.t.elem), arrData(vals.v), idx);
                    TV val(b->CreateLoad(llType(*v.t.elem), vp), *v.t.elem);
                    TV kq = own(TV(call("yen_json_quote", ptrTy(), {ptrTy()}, {k.v}), Ty::strT()));
                    storeReplacing(acc, cat(cat(cat(cat(curAcc, sep), kq), lit(":")), jsonEncode(val)));
                });
                return jsonList("{", "}", acc);
            }
            case Ty::Tuple: {
                TV str = lit("[");
                for (size_t i = 0; i < v.t.elems.size(); ++i) {
                    if (i) str = cat(str, lit(","));
                    str = cat(str, jsonEncode(TV(b->CreateExtractValue(v.v, {(unsigned)i}), v.t.elems[i])));
                }
                return cat(str, lit("]"));
            }
            case Ty::Struct: {
                auto& si = structInfo(v.t.name);
                TV str = lit("{");
                for (size_t i = 0; i < si.fields.size(); ++i) {
                    str = cat(str, lit((i ? ",\"" : "\"") + si.fields[i] + "\":"));
                    str = cat(str, jsonEncode(TV(b->CreateExtractValue(v.v, {(unsigned)i}), si.types[i])));
                }
                return cat(str, lit("}"));
            }
            default: fail("internal: json encoder for `" + v.t.str() + "`");
        }
    }

    // A fresh (+1) value of `t` with every field empty/zero (decoder start state).
    TV defaultValue(const Ty& t) {
        switch (t.k) {
            case Ty::Str: return lit("");
            case Ty::Array: return newArray(*t.elem, 0);
            case Ty::Map: return own(TV(call("yen_map_new", ptrTy(), {i64()}, {ci64(sizeOf(*t.elem))}), t));
            case Ty::Struct: {
                auto& si = structInfo(t.name);
                llvm::Value* agg = llvm::Constant::getNullValue(si.llty);
                for (size_t i = 0; i < si.types.size(); ++i)
                    agg = b->CreateInsertValue(agg, take(defaultValue(si.types[i])).v, {(unsigned)i});
                return own(TV(agg, t));
            }
            case Ty::Tuple: {
                llvm::Value* agg = llvm::Constant::getNullValue(llType(t));
                for (size_t i = 0; i < t.elems.size(); ++i)
                    agg = b->CreateInsertValue(agg, take(defaultValue(t.elems[i])).v, {(unsigned)i});
                return own(TV(agg, t));
            }
            default: return TV(llvm::Constant::getNullValue(llType(t)), t);  // numbers, bools, None, enum #0
        }
    }

    // Decodes into `out` (always leaves a valid +1 value there).
    void jsonDecodeInto(const Ty& t, llvm::Value* cursor, llvm::Value* out) {
        std::string key = t.str();
        auto it = jsonDecFns.find(key);
        llvm::Function* f;
        if (it != jsonDecFns.end()) {
            f = it->second;
        } else {
            auto* ft = llvm::FunctionType::get(llvm::Type::getVoidTy(*ctx), {ptrTy(), ptrTy()}, false);
            f = freshFn("yen.json.dec." + key, ft, [&](llvm::Function* fn) {
                jsonDecFns[key] = fn;
                jsonDecodeBody(t, fn->getArg(0), fn->getArg(1));
                flushTemps(0);
                popScope();
                b->CreateRetVoid();
            });
        }
        b->CreateCall(f, {cursor, out});
    }

    llvm::Value* jEat(llvm::Value* c, char ch) {
        return fromI8(call("yen_json_eat", i8(), {ptrTy(), i8()}, {c, llvm::ConstantInt::get(i8(), ch)}));
    }
    void jExpect(llvm::Value* c, char ch) {
        call("yen_json_expect", llvm::Type::getVoidTy(*ctx), {ptrTy(), i8()}, {c, llvm::ConstantInt::get(i8(), ch)});
    }
    void jFail(llvm::Value* c, const std::string& msg) {
        call("yen_json_fail", llvm::Type::getVoidTy(*ctx), {ptrTy(), ptrTy()}, {c, strConst(msg)});
    }
    llvm::Value* jFailed(llvm::Value* c) { return fromI8(call("yen_json_failed", i8(), {ptrTy()}, {c})); }

    // Loops over the elements of a JSON array/object: `open` was consumed by
    // the caller's check; `item` decodes one element.
    void jsonSeq(llvm::Value* c, char open, char close, const std::function<void()>& item) {
        auto* emptyBB = newBB("json.empty");
        auto* openBB = newBB("json.open");
        auto* loopBB = newBB("json.item");
        auto* nextBB = newBB("json.next");
        auto* endBB = newBB("json.seqend");
        auto* badBB = newBB("json.notopen");
        b->CreateCondBr(jEat(c, open), openBB, badBB);
        b->SetInsertPoint(badBB);
        jFail(c, std::string("expected '") + open + "'");
        b->CreateBr(endBB);
        b->SetInsertPoint(openBB);
        b->CreateCondBr(jEat(c, close), emptyBB, loopBB);
        b->SetInsertPoint(emptyBB);
        b->CreateBr(endBB);
        b->SetInsertPoint(loopBB);
        size_t mark = cur->temps.size();
        item();
        flushTemps(mark);
        auto* moreBB = newBB("json.more");
        b->CreateCondBr(jFailed(c), endBB, moreBB);
        b->SetInsertPoint(moreBB);
        b->CreateCondBr(jEat(c, ','), loopBB, nextBB);
        b->SetInsertPoint(nextBB);
        jExpect(c, close);
        b->CreateBr(endBB);
        b->SetInsertPoint(endBB);
    }

    void jsonDecodeBody(const Ty& t, llvm::Value* c, llvm::Value* out) {
        switch (t.k) {
            case Ty::Str:
                b->CreateStore(call("yen_json_string", ptrTy(), {ptrTy()}, {c}), out);
                return;
            case Ty::Bool:
                b->CreateStore(fromI8(call("yen_json_bool", i8(), {ptrTy()}, {c})), out);
                return;
            case Ty::Int: {
                TV v(call("yen_json_int", i64(), {ptrTy()}, {c}), Ty::intT());
                b->CreateStore(numCast(v, t).v, out);
                return;
            }
            case Ty::Float: {
                TV v(call("yen_json_float", f64(), {ptrTy()}, {c}), Ty::floatT());
                b->CreateStore(numCast(v, t).v, out);
                return;
            }
            case Ty::Option: {
                const Ty& et = *t.elem;
                b->CreateStore(llvm::Constant::getNullValue(llType(t)), out);
                auto* someBB = newBB("json.some");
                auto* endBB = newBB("json.optend");
                llvm::Value* isNull = fromI8(call("yen_json_null", i8(), {ptrTy()}, {c}));
                b->CreateCondBr(isNull, endBB, someBB);
                b->SetInsertPoint(someBB);
                auto* slot = entryAlloca(llType(et), "json.payload");
                jsonDecodeInto(et, c, slot);
                llvm::Value* agg = llvm::Constant::getNullValue(llType(t));
                agg = b->CreateInsertValue(agg, b->getTrue(), {0});
                agg = b->CreateInsertValue(agg, b->CreateLoad(llType(et), slot), {1});
                b->CreateStore(agg, out);
                b->CreateBr(endBB);
                b->SetInsertPoint(endBB);
                return;
            }
            case Ty::Array: {
                const Ty& et = *t.elem;
                TV arr = take(newArray(et, 0));
                b->CreateStore(arr.v, out);
                auto* slot = entryAlloca(llType(et), "json.elem");
                jsonSeq(c, '[', ']', [&] {
                    jsonDecodeInto(et, c, slot);
                    arrPush(TV(arr.v, t), own(TV(b->CreateLoad(llType(et), slot), et)));
                });
                return;
            }
            case Ty::Map: {
                const Ty& vt = *t.elem;
                TV m = take(defaultValue(t));
                b->CreateStore(m.v, out);
                auto* slot = entryAlloca(llType(vt), "json.value");
                jsonSeq(c, '{', '}', [&] {
                    TV k = own(TV(call("yen_json_string", ptrTy(), {ptrTy()}, {c}), Ty::strT()));
                    jExpect(c, ':');
                    jsonDecodeInto(vt, c, slot);
                    storeReplacing(mapPutSlot(TV(m.v, t), k.v), own(TV(b->CreateLoad(llType(vt), slot), vt)));
                });
                return;
            }
            case Ty::Tuple: {
                TV d = take(defaultValue(t));
                b->CreateStore(d.v, out);
                jExpect(c, '[');
                for (size_t i = 0; i < t.elems.size(); ++i) {
                    if (i) jExpect(c, ',');
                    auto* slot = entryAlloca(llType(t.elems[i]), "json.part");
                    jsonDecodeInto(t.elems[i], c, slot);
                    storeReplacing(b->CreateStructGEP(llType(t), out, (unsigned)i),
                                   own(TV(b->CreateLoad(llType(t.elems[i]), slot), t.elems[i])));
                }
                jExpect(c, ']');
                return;
            }
            case Ty::Struct: {
                auto& si = structInfo(t.name);
                TV d = take(defaultValue(t));
                b->CreateStore(d.v, out);
                jsonSeq(c, '{', '}', [&] {
                    TV k = own(TV(call("yen_json_string", ptrTy(), {ptrTy()}, {c}), Ty::strT()));
                    jExpect(c, ':');
                    auto* doneBB = newBB("json.field.done");
                    for (size_t i = 0; i < si.fields.size(); ++i) {
                        auto* hitBB = newBB("json.field." + si.fields[i]);
                        auto* missBB = newBB("json.field.next");
                        llvm::Value* same = b->CreateICmpEQ(
                            call("yen_str_cmp", i64(), {ptrTy(), ptrTy()}, {k.v, strConst(si.fields[i])}), ci64(0));
                        b->CreateCondBr(same, hitBB, missBB);
                        b->SetInsertPoint(hitBB);
                        auto* slot = entryAlloca(llType(si.types[i]), "json.field");
                        jsonDecodeInto(si.types[i], c, slot);
                        storeReplacing(b->CreateStructGEP(si.llty, out, (unsigned)i),
                                       own(TV(b->CreateLoad(llType(si.types[i]), slot), si.types[i])));
                        b->CreateBr(doneBB);
                        b->SetInsertPoint(missBB);
                    }
                    call("yen_json_skip", llvm::Type::getVoidTy(*ctx), {ptrTy()}, {c});  // unknown field
                    b->CreateBr(doneBB);
                    b->SetInsertPoint(doneBB);
                });
                return;
            }
            case Ty::Enum: {
                auto& ei = enums[t.name];
                b->CreateStore(ci64(0), out);
                TV s = own(TV(call("yen_json_string", ptrTy(), {ptrTy()}, {c}), Ty::strT()));
                auto* doneBB = newBB("json.enum.done");
                for (size_t i = 0; i < ei.variants.size(); ++i) {
                    auto* hitBB = newBB("json.enum.hit");
                    auto* missBB = newBB("json.enum.next");
                    // accept "Variant" and "Enum.Variant"
                    llvm::Value* a = b->CreateICmpEQ(call("yen_str_cmp", i64(), {ptrTy(), ptrTy()},
                                                          {s.v, strConst(ei.variants[i])}), ci64(0));
                    llvm::Value* q = b->CreateICmpEQ(call("yen_str_cmp", i64(), {ptrTy(), ptrTy()},
                                                          {s.v, strConst(t.name + "." + ei.variants[i])}), ci64(0));
                    b->CreateCondBr(b->CreateOr(a, q), hitBB, missBB);
                    b->SetInsertPoint(hitBB);
                    b->CreateStore(ci64((int64_t)i), out);
                    b->CreateBr(doneBB);
                    b->SetInsertPoint(missBB);
                }
                jFail(c, "unknown variant of " + t.name);
                b->CreateBr(doneBB);
                b->SetInsertPoint(doneBB);
                return;
            }
            default: fail("internal: json decoder for `" + t.str() + "`");
        }
    }

    // json_parse<T>(text) -> Result<T, string>
    Ty jsonParseTarget(const CallExpr* c, const Ty* hint) {
        auto* v = dynamic_cast<const VariableExpr*>(c->callee.get());
        if (v && !v->typeArgs.empty()) return parseType(v->typeArgs.substr(1, v->typeArgs.size() - 2));
        if (hint && hint->k == Ty::Result && hint->elem && hint->elem->known()) return *hint->elem;
        return Ty::unknown();
    }

    TV emitJsonParse(const CallExpr* c, const Ty* hint) {
        Ty t = jsonParseTarget(c, hint);
        if (!t.known())
            fail("`json_parse` needs the target type: `json_parse<Person>(text)` or "
                 "`let r: Result<Person, string> = json_parse(text);`");
        jsonCheck(t, "json_parse");
        if (c->arguments.size() != 1) fail("`json_parse` takes the JSON text");
        TV text = emitExpr(c->arguments[0].get());
        if (text.t.k != Ty::Str) fail("`json_parse` needs a string");
        llvm::Value* cursor = call("yen_json_begin", ptrTy(), {ptrTy()}, {text.v});
        auto* slot = entryAlloca(llType(t), "json.result");
        jsonDecodeInto(t, cursor, slot);
        llvm::Value* err = call("yen_json_finish", ptrTy(), {ptrTy()}, {cursor});
        Ty rt = Ty::resultT(t, Ty::strT());
        auto* okBB = newBB("json.ok");
        auto* errBB = newBB("json.err");
        auto* endBB = newBB("json.done");
        b->CreateCondBr(b->CreateIsNull(err), okBB, errBB);
        b->SetInsertPoint(okBB);
        llvm::Value* okv = llvm::Constant::getNullValue(llType(rt));
        okv = b->CreateInsertValue(okv, b->getTrue(), {0});
        okv = b->CreateInsertValue(okv, b->CreateLoad(llType(t), slot), {1});
        b->CreateBr(endBB);
        b->SetInsertPoint(errBB);
        releaseValue(TV(b->CreateLoad(llType(t), slot), t));
        llvm::Value* errv = b->CreateInsertValue(llvm::Constant::getNullValue(llType(rt)), err, {2});
        b->CreateBr(endBB);
        b->SetInsertPoint(endBB);
        auto* phi = b->CreatePHI(llType(rt), 2);
        phi->addIncoming(okv, okBB);
        phi->addIncoming(errv, errBB);
        return own(TV(phi, rt));
    }

    // ---- sets: Set<T> is a map from each element's text to the element
    TV newSet(const Ty& et) {
        return own(TV(call("yen_map_new", ptrTy(), {i64()}, {ci64(sizeOf(et))}), Ty::setT(et)));
    }
    llvm::Value* setKey(const TV& x) { return toStr(x).v; }
    void setInsert(const TV& set, const TV& x) {
        const Ty& et = *set.t.elem;
        TV v = implicitConvert(x, et, "set element");
        storeReplacing(mapPutSlot(set, setKey(v)), v);
    }
    llvm::Value* setHas(const TV& set, const TV& x) {
        TV v = implicitConvert(x, *set.t.elem, "set element");
        return b->CreateIsNotNull(call("yen_map_get", ptrTy(), {ptrTy(), ptrTy()}, {set.v, setKey(v)}));
    }
    llvm::Value* setRemove(const TV& set, const TV& x) {
        const Ty& et = *set.t.elem;
        TV v = implicitConvert(x, et, "set element");
        llvm::Value* key = setKey(v);
        if (hasRC(et)) {
            llvm::Value* p = call("yen_map_get", ptrTy(), {ptrTy(), ptrTy()}, {set.v, key});
            auto* hitBB = newBB("set.remove.hit");
            auto* contBB = newBB("set.remove.cont");
            b->CreateCondBr(b->CreateIsNotNull(p), hitBB, contBB);
            b->SetInsertPoint(hitBB);
            releaseValue(TV(b->CreateLoad(llType(et), p), et));
            b->CreateStore(llvm::Constant::getNullValue(llType(et)), p);
            b->CreateBr(contBB);
            b->SetInsertPoint(contBB);
        }
        return fromI8(call("yen_map_remove", i8(), {ptrTy(), ptrTy()}, {set.v, key}));
    }
    TV setElements(const TV& set) {
        return own(TV(call("yen_map_values", ptrTy(), {ptrTy(), ptrTy()}, {set.v, retainSlotOrNull(*set.t.elem)}),
                      Ty::arrayT(*set.t.elem)));
    }
    // union / intersect / difference / symmetric_diff: a new set
    TV setCombine(const std::string& op, const TV& a, const TV& bset) {
        if (a.t != bset.t) fail("set operation on `" + a.t.str() + "` and `" + bset.t.str() + "`");
        TV out = newSet(*a.t.elem);
        TV ea = setElements(a), eb = setElements(bset);
        forEachElement(ea, [&](llvm::Value*, const TV& x) {
            llvm::Value* inB = setHas(bset, x);
            llvm::Value* keep = op == "union" || op == "difference" || op == "symmetric_diff"
                                    ? (op == "union" ? (llvm::Value*)b->getTrue() : b->CreateNot(inB)) : inB;
            auto* yes = newBB("set.keep");
            auto* no = newBB("set.next");
            b->CreateCondBr(keep, yes, no);
            b->SetInsertPoint(yes);
            setInsert(out, x);
            b->CreateBr(no);
            b->SetInsertPoint(no);
        });
        if (op == "union" || op == "symmetric_diff") {
            forEachElement(eb, [&](llvm::Value*, const TV& x) {
                llvm::Value* keep = op == "union" ? (llvm::Value*)b->getTrue() : b->CreateNot(setHas(a, x));
                auto* yes = newBB("set.keep");
                auto* no = newBB("set.next");
                b->CreateCondBr(keep, yes, no);
                b->SetInsertPoint(yes);
                setInsert(out, x);
                b->CreateBr(no);
                b->SetInsertPoint(no);
            });
        }
        return out;
    }

    static bool isSetFn(const std::string& n) { return n.rfind("set_", 0) == 0; }

    // The Set functions (interpreter names). They mutate and return the set
    // itself, so the interpreter idiom `s = set_add(s, x)` works too.
    TV emitSetFn(const std::string& n, const CallExpr* c, const Ty* hint) {
        auto argc = c->arguments.size();
        auto need = [&](size_t k) { if (argc != k) fail("`" + n + "` takes " + std::to_string(k) + " argument(s)"); };
        if (n == "set_new") {
            need(0);
            if (hint && hint->k == Ty::Set && hint->known()) return newSet(*hint->elem);
            fail("cannot infer the element type of this set; annotate it (e.g. `let s: Set<string> = set_new();`)");
        }
        if (n == "set_from_list") {
            need(1);
            Ty listHint = hint && hint->k == Ty::Set ? Ty::arrayT(*hint->elem) : Ty::unknown();
            TV xs = emitExpr(c->arguments[0].get(), listHint.k == Ty::Array ? &listHint : nullptr);
            if (xs.t.k != Ty::Array) fail("`set_from_list` needs an array");
            TV out = newSet(*xs.t.elem);
            forEachElement(xs, [&](llvm::Value*, const TV& x) { setInsert(out, x); });
            return out;
        }
        if (argc == 0) fail("`" + n + "` needs a set");
        TV set = emitExpr(c->arguments[0].get());
        if (set.t.k != Ty::Set) fail("`" + n + "` needs a Set, found `" + set.t.str() + "`");
        auto elem = [&](size_t i) { return emitAs(c->arguments[i].get(), *set.t.elem, "set element"); };
        if (n == "set_add") { need(2); setInsert(set, elem(1)); retainValue(set); return own(TV(set.v, set.t)); }
        if (n == "set_remove") { need(2); setRemove(set, elem(1)); retainValue(set); return own(TV(set.v, set.t)); }
        if (n == "set_contains") { need(2); return {setHas(set, elem(1)), Ty::boolT()}; }
        if (n == "set_size") { need(1); return {call("yen_map_len", i64(), {ptrTy()}, {set.v}), Ty::intT()}; }
        if (n == "set_to_list") { need(1); return setElements(set); }
        if (n == "set_is_subset") {
            need(2);
            TV other = emitExpr(c->arguments[1].get());
            if (other.t != set.t) fail("`set_is_subset` needs two sets of the same type");
            auto* acc = entryAlloca(i1(), "subset");
            b->CreateStore(b->getTrue(), acc);
            forEachElement(setElements(set), [&](llvm::Value*, const TV& x) {
                b->CreateStore(b->CreateAnd(b->CreateLoad(i1(), acc), setHas(other, x)), acc);
            });
            return {b->CreateLoad(i1(), acc), Ty::boolT()};
        }
        static const std::map<std::string, std::string> ops = {{"set_union", "union"}, {"set_intersect", "intersect"},
            {"set_difference", "difference"}, {"set_symmetric_diff", "symmetric_diff"}};
        auto op = ops.find(n);
        if (op != ops.end()) {
            need(2);
            return setCombine(op->second, set, emitExpr(c->arguments[1].get()));
        }
        fail("unknown set function `" + n + "`");
    }

    Ty setFnType(const std::string& n, const std::vector<Ty>& args) {
        auto a0 = args.empty() ? Ty::unknown() : args[0];
        if (n == "set_new") return Ty::setT(Ty::unknown());
        if (n == "set_from_list") return a0.k == Ty::Array ? Ty::setT(*a0.elem) : Ty::unknown();
        if (n == "set_contains" || n == "set_is_subset") return Ty::boolT();
        if (n == "set_size") return Ty::intT();
        if (n == "set_to_list") return a0.k == Ty::Set ? Ty::arrayT(*a0.elem) : Ty::unknown();
        return a0;  // add, remove, union, ...
    }

    // ---- HTTP: server (plain sockets) and client (libcurl)
    static bool isHttpFn(const std::string& n) {
        static const std::set<std::string> fns = {"http_server", "http_server_next", "http_server_respond",
            "http_server_close", "http_get", "http_post", "http_put", "http_patch", "http_delete", "http_request"};
        return fns.count(n) > 0;
    }

    Ty httpType(const std::string& n) {
        if (n == "http_server") return Ty::intT();
        if (n == "http_server_next") return Ty::structT("HttpRequest");
        if (n == "http_server_respond" || n == "http_server_close") return Ty::voidT();
        return Ty::structT("HttpResponse");
    }

    TV emitHttp(const std::string& n, const CallExpr* c) {
        auto argc = c->arguments.size();
        auto arg = [&](size_t i, const Ty& t, const std::string& what) {
            return emitAs(c->arguments[i].get(), t, "argument `" + what + "` of `" + n + "`");
        };
        auto need = [&](size_t lo, size_t hi) {
            if (argc < lo || argc > hi) fail("`" + n + "` takes " + std::to_string(lo) + (lo == hi ? "" : " to " + std::to_string(hi)) + " argument(s)");
        };
        Ty strMap = Ty::mapT(Ty::strT());
        auto* nullp = llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(*ctx));
        if (n == "http_server") {
            need(1, 1);
            TV port = arg(0, Ty::intT(), "port");
            markErrorLine();
            llvm::Value* fd = call("yen_http_server", i64(), {i64()}, {port.v});
            checkError();
            return {fd, Ty::intT()};
        }
        if (n == "http_server_close") {
            need(1, 1);
            call("yen_socket_close", i8(), {i64()}, {arg(0, Ty::intT(), "server").v});
            return {nullptr, Ty::voidT()};
        }
        if (n == "http_server_next") {
            need(1, 1);
            Ty rt = Ty::structT("HttpRequest");
            auto* slot = entryAlloca(llType(rt), "http.req");
            TV srv = arg(0, Ty::intT(), "server");
            markErrorLine();
            call("yen_http_next", llvm::Type::getVoidTy(*ctx), {i64(), ptrTy()}, {srv.v, slot});
            TV req = own(TV(b->CreateLoad(llType(rt), slot), rt));
            checkError();
            return req;
        }
        if (n == "http_server_respond") {
            need(4, 4);
            TV client = arg(0, Ty::intT(), "client");
            TV status = arg(1, Ty::intT(), "status");
            TV headers = arg(2, strMap, "headers");
            TV body = arg(3, Ty::strT(), "body");
            call("yen_http_respond", llvm::Type::getVoidTy(*ctx), {i64(), i64(), ptrTy(), ptrTy()},
                 {client.v, status.v, headers.v, body.v});
            return {nullptr, Ty::voidT()};
        }
        // Client: http_get(url), http_delete(url), http_post/put/patch(url, body[, content_type]),
        // http_request(method, url, headers, body).
        usesCurl = true;
        llvm::Value *method, *url, *headers = nullp, *body = nullp;
        if (n == "http_request") {
            need(4, 4);
            method = arg(0, Ty::strT(), "method").v;
            url = arg(1, Ty::strT(), "url").v;
            headers = arg(2, strMap, "headers").v;
            body = arg(3, Ty::strT(), "body").v;
        } else if (n == "http_get" || n == "http_delete") {
            need(1, 1);
            method = strConst(n == "http_get" ? "GET" : "DELETE");
            url = arg(0, Ty::strT(), "url").v;
        } else {
            need(2, 3);
            std::string m = n.substr(5);
            for (auto& ch : m) ch = (char)std::toupper((unsigned char)ch);
            method = strConst(m);
            url = arg(0, Ty::strT(), "url").v;
            body = arg(1, Ty::strT(), "body").v;
            TV hm = own(TV(call("yen_map_new", ptrTy(), {i64()}, {ci64(8)}), strMap));
            TV ctype = argc == 3 ? arg(2, Ty::strT(), "content_type") : lit("application/x-www-form-urlencoded");
            storeReplacing(mapPutSlot(hm, strConst("Content-Type")), ctype);
            headers = hm.v;
        }
        Ty rt = Ty::structT("HttpResponse");
        auto* slot = entryAlloca(llType(rt), "http.resp");
        markErrorLine();
        call("yen_http_request", llvm::Type::getVoidTy(*ctx), {ptrTy(), ptrTy(), ptrTy(), ptrTy(), ptrTy()},
             {method, url, headers, body, slot});
        TV resp = own(TV(b->CreateLoad(llType(rt), slot), rt));
        checkError();
        return resp;
    }

    // ---- native standard library: simple runtime calls
    // Signature letters: S string, I int, F float, B bool, A [string], V void.
    // Flags: 'E' raises catchable errors (checked after the call), 'R' needs the regex runtime.
    struct StdFn { const char* rt; const char* params; char ret; const char* flags = ""; };
    static const std::map<std::string, StdFn>& stdFns() {
        static const std::map<std::string, StdFn> m = {
            {"fs_exists", {"yen_fs_exists", "S", 'B'}},        {"os_exists", {"yen_fs_exists", "S", 'B'}},
            {"fs_is_file", {"yen_fs_is_file", "S", 'B'}},      {"fs_is_directory", {"yen_fs_is_dir", "S", 'B'}},
            {"os_is_dir", {"yen_fs_is_dir", "S", 'B'}},        {"fs_file_size", {"yen_fs_size", "S", 'I'}},
            {"fs_create_dir", {"yen_fs_mkdir", "S", 'B'}},     {"os_mkdir", {"yen_fs_mkdir", "S", 'B'}},
            {"fs_remove", {"yen_fs_remove", "S", 'B'}},        {"os_rm", {"yen_fs_remove", "S", 'B'}},
            {"fs_list_dir", {"yen_fs_list_dir", "S", 'A'}},    {"os_ls", {"yen_fs_list_dir", "S", 'A'}},
            {"fs_copy", {"yen_fs_copy", "SS", 'B'}},           {"fs_abs_path", {"yen_fs_abs_path", "S", 'S'}},
            {"io_read_lines", {"yen_read_lines", "S", 'A'}},
            {"os_cwd", {"yen_os_cwd", "", 'S'}},               {"os_platform", {"yen_os_platform", "", 'S'}},
            {"os_arch", {"yen_os_arch", "", 'S'}},             {"os_hostname", {"yen_os_hostname", "", 'S'}},
            {"os_pid", {"yen_os_pid", "", 'I'}},               {"os_exec", {"yen_os_exec", "S", 'S'}},
            {"os_exec_status", {"yen_os_exec_status", "S", 'I'}},
            {"env_get", {"yen_env_get", "S", 'S'}},            {"env_set", {"yen_env_set", "SS", 'V'}},
            {"os_set_env", {"yen_env_set", "SS", 'V'}},
            {"path_join", {"yen_path_join", "SS", 'S'}},       {"path_basename", {"yen_path_basename", "S", 'S'}},
            {"path_dirname", {"yen_path_dirname", "S", 'S'}},  {"path_extension", {"yen_path_extension", "S", 'S'}},
            {"path_stem", {"yen_path_stem", "S", 'S'}},        {"path_is_absolute", {"yen_path_is_absolute", "S", 'B'}},
            {"str_pad_left", {"yen_str_pad_left", "SIS", 'S'}}, {"str_pad_right", {"yen_str_pad_right", "SIS", 'S'}},
            {"str_reverse", {"yen_str_reverse", "S", 'S'}},    {"str_count", {"yen_str_count", "SS", 'I'}},
            {"str_is_numeric", {"yen_str_is_numeric", "S", 'B'}},
            {"str_from_char_code", {"yen_str_from_char_code", "I", 'S'}},
            {"str_char_code", {"yen_str_char_code", "SI", 'I'}},
            {"time_now", {"yen_time_now", "", 'F'}},           {"time_timestamp", {"yen_time_timestamp", "", 'I'}},
            // regular expressions (ECMAScript syntax): regex_x(text, pattern, ...)
            {"regex_match", {"yen_regex_match", "SS", 'B', "R"}},
            {"regex_search", {"yen_regex_search", "SS", 'O', "R"}},
            {"regex_find_all", {"yen_regex_find_all", "SS", 'A', "R"}},
            {"regex_replace", {"yen_regex_replace", "SSS", 'S', "R"}},
            {"regex_split", {"yen_regex_split", "SS", 'A', "R"}},
            {"regex_captures", {"yen_regex_captures", "SS", 'A', "R"}},
            // TCP sockets
            {"socket_tcp", {"yen_socket_tcp", "", 'I', "E"}},
            {"socket_bind", {"yen_socket_bind", "SSI", 'B', "E"}},  // fd is an int: see emitStdFn
            {"socket_listen", {"yen_socket_listen", "II", 'B', "E"}},

            {"socket_connect", {"yen_socket_connect", "ISI", 'B', "E"}},
            {"socket_send", {"yen_socket_send", "IS", 'I', "E"}},
            {"socket_recv", {"yen_socket_recv", "II", 'S', "E"}},
            {"socket_close", {"yen_socket_close", "I", 'B'}},
            {"socket_udp", {"yen_socket_udp", "", 'I', "E"}},
            {"socket_send_to", {"yen_socket_send_to", "ISIS", 'I', "E"}},
            // CSV: rows of fields ([[string]], 'G' = [[string]])
            {"csv_parse", {"yen_csv_parse", "S", 'G'}},
            {"csv_read", {"yen_csv_read", "S", 'G'}},
            {"csv_stringify", {"yen_csv_stringify", "T", 'S'}},
            {"csv_write", {"yen_csv_write", "ST", 'B'}},
            {"color_rgb", {"yen_color_rgb", "IIIS", 'S'}},
            // datetime: float seconds since the epoch, local time
            {"datetime_now", {"yen_datetime_now", "", 'F'}},
            {"datetime_format", {"yen_datetime_format", "FS", 'S'}},
            {"datetime_parse", {"yen_datetime_parse", "SS", 'F'}},
            {"datetime_add", {"yen_datetime_add", "FF", 'F'}},
            {"datetime_diff", {"yen_datetime_diff", "FF", 'F'}},
        };
        return m;
    }

    static Ty stdRetType(char r) {
        switch (r) {
            case 'S': return Ty::strT();
            case 'I': return Ty::intT();
            case 'F': return Ty::floatT();
            case 'B': return Ty::boolT();
            case 'A': return Ty::arrayT(Ty::strT());
            case 'O': return Ty::optionT(Ty::strT());
            case 'G': return Ty::arrayT(Ty::arrayT(Ty::strT()));
            default: return Ty::voidT();
        }
    }

    bool emitStdFn(const std::string& name, std::vector<TV>& a, TV& out) {
        auto it = stdFns().find(name);
        if (it == stdFns().end()) return false;
        const StdFn& f = it->second;
        std::string ps = f.params;
        if (name == "socket_bind") ps = "ISI";
        // Optional trailing arguments: socket_listen(fd[, backlog]), socket_recv(fd[, max]).
        if ((name == "socket_listen" || name == "socket_recv") && a.size() == 1)
            a.push_back(TV(ci64(name == "socket_recv" ? 4096 : 16), Ty::intT()));
        if (a.size() != ps.size())
            fail("`" + name + "` takes " + std::to_string(ps.size()) + " argument(s), got " + std::to_string(a.size()));
        if (std::string(f.flags).find('R') != std::string::npos) usesRegex = true;
        std::vector<llvm::Type*> lts;
        std::vector<llvm::Value*> vs;
        for (size_t i = 0; i < ps.size(); ++i) {
            if (ps[i] == 'S') {
                if (a[i].t.k != Ty::Str) fail("argument " + std::to_string(i + 1) + " of `" + name + "` must be a string");
                lts.push_back(ptrTy());
                vs.push_back(a[i].v);
            } else if (ps[i] == 'I') {
                if (!a[i].t.isInt()) fail("argument " + std::to_string(i + 1) + " of `" + name + "` must be an integer");
                lts.push_back(i64());
                vs.push_back(intCast(a[i].v, a[i].t, Ty::intT()));
            } else if (ps[i] == 'T') {  // a table: [[string]]
                if (a[i].t != Ty::arrayT(Ty::arrayT(Ty::strT())))
                    fail("argument " + std::to_string(i + 1) + " of `" + name + "` must be rows of strings ([[string]])");
                lts.push_back(ptrTy());
                vs.push_back(a[i].v);
            } else if (ps[i] == 'F') {
                if (!a[i].t.isNum()) fail("argument " + std::to_string(i + 1) + " of `" + name + "` must be a number");
                lts.push_back(f64());
                vs.push_back(numCast(a[i], Ty::floatT()).v);
            }
        }
        Ty rt = stdRetType(f.ret);
        llvm::Type* lr = f.ret == 'B' ? i8() : f.ret == 'V' ? llvm::Type::getVoidTy(*ctx) :
                         f.ret == 'O' ? ptrTy() : llType(rt);
        if (std::string(f.flags).find('E') != std::string::npos) markErrorLine();
        llvm::Value* r = call(f.rt, lr, lts, vs);
        if (std::string(f.flags).find('E') != std::string::npos) checkError();
        if (f.ret == 'O') {  // a nullable string -> Option<string>
            llvm::Value* agg = llvm::Constant::getNullValue(llType(rt));
            agg = b->CreateInsertValue(agg, b->CreateIsNotNull(r), {0});
            agg = b->CreateInsertValue(agg, r, {1});
            out = own(TV(agg, rt));
        } else if (f.ret == 'V') out = {nullptr, rt};
        else if (f.ret == 'B') out = {fromI8(r), rt};
        else if (f.ret == 'S' || f.ret == 'A' || f.ret == 'G') out = own(TV(r, rt));
        else out = {r, rt};
        return true;
    }

    Ty memType(const std::string& suffix) {
        if (suffix == "ptr") return Ty::ptrT();
        static const std::set<std::string> ok = {"i8", "u8", "i16", "u16", "i32", "u32", "i64", "u64", "f32", "f64"};
        if (!ok.count(suffix)) fail("unknown memory access type `" + suffix + "` (use i8..u64, f32, f64 or ptr)");
        return parseType(suffix);
    }

    Ty builtinMethodType(const Ty& o, const std::string& m, const std::vector<Ty>& args) {
        auto arg = [&](size_t i) { return i < args.size() ? args[i] : Ty::unknown(); };
        if (o.k == Ty::Chan) return chanBuiltinType(m, o);
        if (o.k == Ty::Set) {
            if (m == "has" || m == "contains" || m == "remove" || m == "is_empty") return Ty::boolT();
            if (m == "len" || m == "size") return Ty::intT();
            if (m == "add") return Ty::voidT();
            if (m == "to_list" || m == "values") return Ty::arrayT(*o.elem);
            if (m == "union" || m == "intersect" || m == "difference") return o;
            return Ty::unknown();
        }
        if (o.k == Ty::Atomic) {
            if (m == "add" || m == "sub" || m == "get" || m == "inc" || m == "dec") return Ty::intT();
            if (m == "cas" || m == "compare_and_swap") return Ty::boolT();
            if (m == "set") return Ty::voidT();
            return Ty::unknown();
        }
        if (o.k == Ty::Mutex) {
            if (m == "try_lock") return Ty::boolT();
            if (m == "lock" || m == "unlock") return Ty::voidT();
            return Ty::unknown();
        }
        if (o.k == Ty::Option || o.k == Ty::Result) {
            if (m == "is_some" || m == "is_none" || m == "is_ok" || m == "is_err") return Ty::boolT();
            if (m == "unwrap" || m == "expect" || m == "unwrap_or") return *o.elem;
            if (m == "unwrap_err" && o.k == Ty::Result) return *o.err;
            return Ty::unknown();
        }
        if (o.k == Ty::Map) {
            if (m == "len" || m == "length" || m == "size") return Ty::intT();
            if (m == "has" || m == "contains_key" || m == "contains" || m == "remove" || m == "is_empty") return Ty::boolT();
            if (m == "keys") return Ty::arrayT(Ty::strT());
            if (m == "values") return Ty::arrayT(*o.elem);
            if (m == "get") return Ty::optionT(*o.elem);
            if (m == "get_or") return *o.elem;
            if (m == "set") return Ty::voidT();
            return Ty::unknown();
        }
        if (o.k == Ty::Array) {
            const Ty& et = *o.elem;
            if (m == "map") {
                Ty r = callResultType(arg(0), {et});
                return r.k == Ty::Unknown ? r : Ty::arrayT(r);
            }
            if (m == "flat_map") return callResultType(arg(0), {et});
            if (m == "enumerate") return Ty::arrayT(Ty::tupleT({Ty::intT(), et}));
            if (m == "zip") return arg(0).k == Ty::Array ? Ty::arrayT(Ty::tupleT({et, *arg(0).elem})) : Ty::unknown();
            if (m == "filter" || m == "sort_by" || m == "take" || m == "drop") return o;
            if (m == "reduce") return arg(0);
            if (m == "find") return Ty::optionT(et);
            if (m == "any" || m == "all") return Ty::boolT();
            if (m == "count" || m == "index_of") return Ty::intT();
            if (m == "each" || m == "for_each") return Ty::voidT();
            if (m == "len" || m == "length") return Ty::intT();
            if (m == "push" || m == "reverse" || m == "sort") return o;
            if (m == "pop" || m == "first" || m == "last") return *o.elem;
            if (m == "try_pop") return Ty::optionT(*o.elem);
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
            if (o.isInt() && m.rfind("wrapping_", 0) == 0) return o;
            if (o.isInt() && m.rfind("checked_", 0) == 0) return Ty::optionT(o);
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

    // ---- inference from later uses
    // `var xs = [];`, `let m = {};` and `var best = None;` get their element
    // type from the first later statement that fixes it: `xs.push(e)`,
    // `m[k] = v`, `m.set(k, v)`, `best = Some(e)`, `xs = expr`, `xs += [e]`.
    static bool incompleteType(const Ty& t) {
        return (t.k == Ty::Array || t.k == Ty::Map || t.k == Ty::Option || t.k == Ty::Chan || t.k == Ty::Set) && !t.known();
    }

    // `[]` and `{}` infer as unknown: give them their shape.
    static Ty literalShape(const Expression* e, const Ty& t) {
        if (t.k != Ty::Unknown) return t;
        if (auto* li = dynamic_cast<const ListExpr*>(e); li && li->elements.empty()) return Ty::arrayT(Ty::unknown());
        if (auto* mp = dynamic_cast<const MapExpr*>(e); mp && mp->pairs.empty()) return Ty::mapT(Ty::unknown());
        return t;
    }

    static bool isVarNamed(const Expression* e, const std::string& name) {
        auto* v = dynamic_cast<const VariableExpr*>(e);
        return v && v->name == name;
    }

    Ty useInExpr(const Expression* e, const std::string& name, Env& env) {
        auto* c = dynamic_cast<const CallExpr*>(e);
        if (!c) return Ty::unknown();
        auto* g = dynamic_cast<const GetExpr*>(c->callee.get());
        if (g && isVarNamed(g->object.get(), name) && !c->arguments.empty()) {
            const std::string& m = g->name;
            if (m == "push" || m == "append" || m == "add" || m == "insert")
                return Ty::arrayT(inferExpr(c->arguments.back().get(), env));
            if (m == "set" && c->arguments.size() == 2) return Ty::mapT(inferExpr(c->arguments[1].get(), env));
            if (m == "send") return Ty::chanT(inferExpr(c->arguments.back().get(), env));
            if (m == "add" && c->arguments.size() == 1) return Ty::setT(inferExpr(c->arguments[0].get(), env));
        }
        auto* fv = dynamic_cast<const VariableExpr*>(c->callee.get());
        if (fv && fv->name == "send" && c->arguments.size() == 2 && isVarNamed(c->arguments[0].get(), name))
            return Ty::chanT(inferExpr(c->arguments[1].get(), env));
        if (fv && fv->name == "set_add" && c->arguments.size() == 2 && isVarNamed(c->arguments[0].get(), name))
            return Ty::setT(inferExpr(c->arguments[1].get(), env));
        return Ty::unknown();
    }

    Ty useIn(const Statement* s, const std::string& name, Env& env) {
        if (!s) return Ty::unknown();
        if (auto* x = dynamic_cast<const ExpressionStmt*>(s)) return useInExpr(x->expression.get(), name, env);
        if (auto* x = dynamic_cast<const AssignStmt*>(s))
            return x->name == name ? inferExpr(x->expression.get(), env) : Ty::unknown();
        if (auto* x = dynamic_cast<const IndexAssignStmt*>(s)) {
            if (!isVarNamed(x->listExpr.get(), name)) return Ty::unknown();
            Ty v = literalShape(x->valueExpr.get(), inferExpr(x->valueExpr.get(), env));
            return inferExpr(x->indexExpr.get(), env).k == Ty::Str ? Ty::mapT(v) : Ty::arrayT(v);
        }
        if (auto* x = dynamic_cast<const CompoundAssignStmt*>(s)) {
            if (x->name != name) return Ty::unknown();
            Ty t = inferExpr(x->expression.get(), env);
            return t.k == Ty::Array ? t : Ty::unknown();
        }
        auto inScope = [&](const std::function<Ty()>& f) {
            env.scopes.emplace_back();
            Ty t = f();
            env.scopes.pop_back();
            return t;
        };
        if (auto* x = dynamic_cast<const BlockStmt*>(s)) {
            return inScope([&] {
                auto stmts = restOf(x->statements, 0);
                Ty acc = Ty::unknown();  // partial knowledge, e.g. {string: [?]}
                for (size_t i = 0; i < stmts.size(); ++i) {
                    Ty t = useIn(stmts[i], name, env);
                    if (t.known()) return t;
                    if (t.k != Ty::Unknown) {
                        acc = merge(acc, t);
                        env.scopes.back()[name] = merge(lookupEnvLocal(env, name), acc);
                    }
                    if (auto* l = dynamic_cast<const LetStmt*>(stmts[i]); l && l->name == name) break;  // shadowed
                    inferRefining(stmts, i, env);
                }
                return acc;
            });
        }
        if (auto* x = dynamic_cast<const IfStmt*>(s)) {
            Ty t = inScope([&] { return useIn(x->thenBranch.get(), name, env); });
            if (t.known()) return t;
            return merge(t, inScope([&] { return useIn(x->elseBranch.get(), name, env); }));
        }
        if (auto* x = dynamic_cast<const WhileStmt*>(s)) return inScope([&] { return useIn(x->body.get(), name, env); });
        if (auto* x = dynamic_cast<const DoWhileStmt*>(s)) return inScope([&] { return useIn(x->body.get(), name, env); });
        if (auto* x = dynamic_cast<const LoopStmt*>(s)) return inScope([&] { return useIn(x->body.get(), name, env); });
        if (auto* x = dynamic_cast<const RepeatStmt*>(s)) {
            return inScope([&] {
                if (!x->varName.empty()) env.scopes.back()[x->varName] = inferExpr(x->count.get(), env);
                return useIn(x->body.get(), name, env);
            });
        }
        if (auto* x = dynamic_cast<const ForStmt*>(s)) {
            if (x->var == name) return Ty::unknown();
            return inScope([&] {
                env.scopes.back()[x->var] = forVarType(x->iterable.get(), env);
                return useIn(x->body.get(), name, env);
            });
        }
        if (auto* x = dynamic_cast<const ForDestructureStmt*>(s)) {
            return inScope([&] {
                Ty it = inferExpr(x->iterable.get(), env);
                Ty et = it.k == Ty::Map ? Ty::tupleT({Ty::strT(), *it.elem}) : forVarType(x->iterable.get(), env);
                auto ts = destructTypes(et, x->vars.size(), false);
                for (size_t i = 0; i < x->vars.size() && i < ts.size(); ++i) env.scopes.back()[x->vars[i]] = ts[i];
                return useIn(x->body.get(), name, env);
            });
        }
        if (auto* x = dynamic_cast<const TryCatchStmt*>(s)) {
            Ty t = inScope([&] { return useIn(x->tryBlock.get(), name, env); });
            if (!t.known() && x->catchBlock)
                t = inScope([&] {
                    env.scopes.back()[x->errorVar] = Ty::strT();
                    return useIn(x->catchBlock.get(), name, env);
                });
            if (!t.known()) t = inScope([&] { return useIn(x->finallyBlock.get(), name, env); });
            return t;
        }
        if (auto* x = dynamic_cast<const MatchStmt*>(s)) {
            Ty subj = inferExpr(x->expr.get(), env);
            for (auto& arm : x->arms) {
                Ty t = inScope([&] {
                    bindPatternTypes(arm.pattern.get(), subj, env);
                    return useIn(arm.body.get(), name, env);
                });
                if (t.known()) return t;
            }
        }
        return Ty::unknown();
    }

    // Infers statement i of a sequence, completing a `let` of an empty literal.
    void inferRefining(const std::vector<const Statement*>& stmts, size_t i, Env& env) {
        inferStmt(stmts[i], env);
        auto* l = dynamic_cast<const LetStmt*>(stmts[i]);
        if (!l || l->typeAnnotation) return;
        Ty t = literalShape(l->expression.get(), env.scopes.back()[l->name]);
        if (!incompleteType(t)) return;
        std::vector<const Statement*> rest(stmts.begin() + (long)i + 1, stmts.end());
        env.scopes.back()[l->name] = refineFromUses(l->name, t, rest, env);
    }

    // Completes `t` (the type of `name`, declared just before `rest`).
    Ty refineFromUses(const std::string& name, const Ty& t0, const std::vector<const Statement*>& rest, Env env) {
        if (!incompleteType(t0)) return t0;
        Ty t = t0;
        env.scopes.emplace_back();
        env.scopes.back()[name] = t;
        for (size_t i = 0; i < rest.size(); ++i) {
            Ty u = useIn(rest[i], name, env);
            if (u.k == t.k) {
                Ty m = merge(t, u);
                if (m.known()) return m;
                t = m;  // partly known (e.g. {string: [?]}): keep looking
                env.scopes.back()[name] = t;
            }
            if (auto* l = dynamic_cast<const LetStmt*>(rest[i]); l && l->name == name) break;
            inferRefining(rest, i, env);
        }
        return t;
    }

    static std::vector<const Statement*> restOf(const std::vector<std::unique_ptr<Statement>>& v, size_t from) {
        std::vector<const Statement*> r;
        for (size_t i = from; i < v.size(); ++i) r.push_back(v[i].get());
        return r;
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
        if (to.k == Ty::Func && (v.t.k == Ty::Closure || v.t.k == Ty::FnRef)) return boxFunction(v, to);
        if (to.k == Ty::Dyn && v.t.k == Ty::Struct) {
            if (!implementsTrait(v.t.name, to.name))
                fail("struct `" + v.t.name + "` does not implement trait `" + to.name + "` (needed for " + what + ")");
            return boxDyn(v, to);
        }
        if (v.t.k == Ty::Class && to.k == Ty::Class && isSubclass(v.t.name, to.name)) {
            TV up = v;  // same object, seen as its base class
            up.t = to;
            return up;
        }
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
            auto* n = dynamic_cast<const NumberExpr*>(e);
            bool u64Literal = n && n->aboveI64 && to.bits == 64 && !to.sign;
            if (n && n->aboveI64 && !u64Literal)
                fail("literal `" + std::to_string((uint64_t)v) + "` does not fit in `" + to.str() + "`; use a `u64`");
            if (!u64Literal) checkIntRange(v, to);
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
        if (auto* n = dynamic_cast<const NumberExpr*>(e)) return n->isInteger ? n->intValue : (int64_t)n->value;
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

    // ---- strings
    TV lit(const std::string& text) { return TV(strConst(text), Ty::strT()); }  // immortal, borrowed
    TV cat(const TV& a, const TV& c) {
        return own(TV(call("yen_str_concat", ptrTy(), {ptrTy(), ptrTy()}, {a.v, c.v}), Ty::strT()));
    }

    // One piece of a string being built: signed integers (also `str(int)`)
    // are formatted into a stack buffer, so they cost no allocation.
    TV pieceStr(const Expression* e, bool& onStack) {
        const Expression* inner = e;
        if (auto* c = dynamic_cast<const CallExpr*>(e)) {
            auto* v = dynamic_cast<const VariableExpr*>(c->callee.get());
            VarRef dummy;
            if (v && v->name == "str" && c->arguments.size() == 1 && !functions.count("str") && !lookupVar("str", dummy) &&
                typeOfNow(c->arguments[0].get()).isInt())
                inner = c->arguments[0].get();
        }
        Ty t = typeOfNow(inner);
        if (t.isInt() && t.sign) {
            TV n = emitExpr(inner);
            auto* buf = entryAlloca(llvm::ArrayType::get(i8(), 24), "intbuf");
            onStack = true;
            return TV(call("yen_i64_fmt", ptrTy(), {i64(), ptrTy()}, {intCast(n.v, n.t, Ty::intT()), buf}), Ty::strT());
        }
        return toStr(emitExpr(e));
    }

    // Joins string pieces with a single allocation. `stack`: some pieces live
    // in stack buffers, so the result must always be a fresh string.
    TV catN(const std::vector<TV>& pieces, bool stack = false) {
        if (pieces.empty()) return lit("");
        if (!stack && pieces.size() == 1) return pieces[0];
        if (!stack && pieces.size() == 2) return cat(pieces[0], pieces[1]);
        auto* arrTy = llvm::ArrayType::get(ptrTy(), pieces.size());
        auto* slot = entryAlloca(arrTy, "concat.parts");
        for (size_t i = 0; i < pieces.size(); ++i)
            b->CreateStore(pieces[i].v, b->CreateConstInBoundsGEP2_32(arrTy, slot, 0, (unsigned)i));
        return own(TV(call("yen_str_concat_n", ptrTy(), {ptrTy(), i64()}, {slot, ci64((int64_t)pieces.size())}),
                      Ty::strT()));
    }

    // The operands of a chain of string `+` (a + b + c ...), left to right.
    // Only nodes whose own type is string are flattened, so `1 + 2 + "a"`
    // still adds the numbers first.
    void stringAddPieces(const Expression* e, std::vector<const Expression*>& out) {
        auto* bin = dynamic_cast<const BinaryExpr*>(e);
        if (bin && bin->op == BinaryOp::Add && typeOfNow(e).k == Ty::Str && !hasUserAdd(bin)) {
            stringAddPieces(bin->left.get(), out);
            out.push_back(bin->right.get());
            return;
        }
        out.push_back(e);
    }

    bool hasUserAdd(const BinaryExpr* bin) {
        Ty l = typeOfNow(bin->left.get());
        return l.k == Ty::Class || l.k == Ty::Struct;  // operator overloading: leave to binaryValues
    }
    TV rtStr(const std::string& fn, std::vector<llvm::Type*> ps, std::vector<llvm::Value*> as) {
        return own(TV(call(fn, ptrTy(), ps, as), Ty::strT()));
    }

    // Builds a string inside a branch: temporaries made there are released
    // before leaving the branch and the result is returned as +1.
    TV branchStr(const std::function<TV()>& build) {
        size_t mark = cur->temps.size();
        TV r = take(build());
        flushTemps(mark);
        return r;
    }

    // Converts any value to a string. The result may be borrowed (for
    // strings) or an owned temporary.
    TV toStr(const TV& v) {
        switch (v.t.k) {
            case Ty::Str: return v;
            case Ty::Int:
                if (v.t.sign) return rtStr("yen_i64_to_str", {i64()}, {intCast(v.v, v.t, Ty::intT())});
                return rtStr("yen_u64_to_str", {i64()}, {b->CreateZExt(v.v, i64())});
            case Ty::Float:
                return rtStr("yen_f64_to_str", {f64()}, {b->CreateFPExt(v.v, f64())});
            case Ty::Bool:
                return rtStr("yen_bool_to_str", {i8()}, {toI8(v.v)});
            case Ty::Enum: {
                auto& ei = enums[v.t.name];
                if (ei.hasData) return dataEnumToStr(v);
                auto* slot = b->CreateGEP(ei.names->getValueType(), ei.names, {ci64(0), v.v});
                return TV(b->CreateLoad(ptrTy(), slot), Ty::strT());  // immortal names
            }
            case Ty::Option: case Ty::Result: {
                auto* goodBB = newBB("str.good");
                auto* badBB = newBB("str.bad");
                auto* endBB = newBB("str.end");
                b->CreateCondBr(isGood(v), goodBB, badBB);
                b->SetInsertPoint(goodBB);
                TV gs = branchStr([&] {
                    return cat(cat(lit(v.t.k == Ty::Option ? "Some(" : "Ok("), toStr(payload(v))), lit(")"));
                });
                auto* gEnd = b->GetInsertBlock();
                b->CreateBr(endBB);
                b->SetInsertPoint(badBB);
                TV bs = branchStr([&] {
                    if (v.t.k == Ty::Option) return lit("None");
                    return cat(cat(lit("Err("), toStr(errPayload(v))), lit(")"));
                });
                auto* bEnd = b->GetInsertBlock();
                b->CreateBr(endBB);
                b->SetInsertPoint(endBB);
                auto* phi = b->CreatePHI(ptrTy(), 2);
                phi->addIncoming(gs.v, gEnd);
                phi->addIncoming(bs.v, bEnd);
                return own(TV(phi, Ty::strT()));
            }
            case Ty::Map: {
                TV keys = own(TV(call("yen_map_keys", ptrTy(), {ptrTy()}, {v.v}), Ty::arrayT(Ty::strT())));
                TV vals = own(TV(call("yen_map_values", ptrTy(), {ptrTy(), ptrTy()}, {v.v, retainSlotOrNull(*v.t.elem)}),
                                 Ty::arrayT(*v.t.elem)));
                llvm::Value* acc = entryAlloca(ptrTy(), "mapstr");
                b->CreateStore(strConst("{"), acc);
                forEachElement(keys, [&](llvm::Value* idx, const TV& k) {
                    TV sep(b->CreateSelect(b->CreateICmpEQ(idx, ci64(0)), strConst(""), strConst(", ")), Ty::strT());
                    TV curAcc(b->CreateLoad(ptrTy(), acc), Ty::strT());
                    llvm::Value* vp = b->CreateInBoundsGEP(llType(*v.t.elem), arrData(vals.v), idx);
                    TV val(b->CreateLoad(llType(*v.t.elem), vp), *v.t.elem);
                    TV next = cat(cat(cat(cat(curAcc, sep), k), lit(": ")), toStr(val));
                    storeReplacing(acc, next);
                });
                TV body = own(TV(b->CreateLoad(ptrTy(), acc), Ty::strT()));
                return cat(body, lit("}"));
            }
            case Ty::Class: return classToStr(v);
            case Ty::Ptr: return rtStr("yen_ptr_to_str", {ptrTy()}, {v.v});
            case Ty::Atomic:
                return toStr(TV(call("yen_atomic_get", i64(), {ptrTy()}, {v.v}), Ty::intT()));
            case Ty::Mutex: return lit("Mutex");
            case Ty::Set: {
                TV els = setElements(v);
                llvm::Value* acc = entryAlloca(ptrTy(), "setstr");
                b->CreateStore(strConst("{"), acc);
                forEachElement(els, [&](llvm::Value* idx, const TV& el) {
                    TV sep(b->CreateSelect(b->CreateICmpEQ(idx, ci64(0)), strConst(""), strConst(", ")), Ty::strT());
                    storeReplacing(acc, cat(cat(TV(b->CreateLoad(ptrTy(), acc), Ty::strT()), sep), toStr(el)));
                });
                return cat(own(TV(b->CreateLoad(ptrTy(), acc), Ty::strT())), lit("}"));
            }
            case Ty::Dyn: {
                llvm::Value* slot = entryAlloca(ptrTy(), "dyn.str");
                auto* endBB = newBB("dyn.str.end");
                b->CreateStore(strConst(v.t.name), slot);
                auto* sw = b->CreateSwitch(b->CreateLoad(i64(), v.v), endBB);
                for (auto& sn : traitImpls[v.t.name]) {
                    auto* bb = newBB("dyn.str." + sn);
                    sw->addCase(llvm::cast<llvm::ConstantInt>(ci64(structId(sn))), bb);
                    b->SetInsertPoint(bb);
                    size_t mark = cur->temps.size();
                    auto& si = structInfo(sn);
                    TV inner(b->CreateLoad(si.llty, b->CreateGEP(i8(), v.v, ci64(16))), Ty::structT(sn));
                    b->CreateStore(take(toStr(inner)).v, slot);
                    flushTemps(mark);
                    b->CreateBr(endBB);
                }
                b->SetInsertPoint(endBB);
                return own(TV(b->CreateLoad(ptrTy(), slot), Ty::strT()));
            }
            case Ty::Tuple: {
                TV str = lit("(");
                for (size_t i = 0; i < v.t.elems.size(); ++i) {
                    if (i) str = cat(str, lit(", "));
                    str = cat(str, toStr(TV(b->CreateExtractValue(v.v, {(unsigned)i}), v.t.elems[i])));
                }
                return cat(str, lit(")"));
            }
            case Ty::Struct: {
                if (structInfo(v.t.name).methods.count("toString"))
                    return toStr(callInstance(structInfo(v.t.name).methods["toString"], v.t.name, pinToSlot(v), {}));
                auto& si = structInfo(v.t.name);
                TV str = lit(unqualified(si.base.empty() ? v.t.name : si.base) + "(");
                for (size_t i = 0; i < si.fields.size(); ++i) {
                    str = cat(str, lit((i ? ", " : "") + si.fields[i] + ": "));
                    TV fv(b->CreateExtractValue(v.v, {(unsigned)i}), si.types[i]);
                    str = cat(str, toStr(fv));
                }
                return cat(str, lit(")"));
            }
            case Ty::Array: {
                llvm::Value* acc = entryAlloca(ptrTy(), "arrstr");
                b->CreateStore(strConst("["), acc);
                forEachElement(v, [&](llvm::Value* idx, const TV& el) {
                    TV sep(b->CreateSelect(b->CreateICmpEQ(idx, ci64(0)), strConst(""), strConst(", ")), Ty::strT());
                    TV curAcc(b->CreateLoad(ptrTy(), acc), Ty::strT());
                    storeReplacing(acc, cat(cat(curAcc, sep), toStr(el)));
                });
                TV body = own(TV(b->CreateLoad(ptrTy(), acc), Ty::strT()));
                return cat(body, lit("]"));
            }
            default: break;
        }
        fail("cannot convert `" + v.t.str() + "` to string");
    }

    TV dataEnumToStr(const TV& v) {
        auto& ei = enums[v.t.name];
        auto* endBB = newBB("enumstr.end");
        auto* acc = entryAlloca(ptrTy(), "enumstr");
        b->CreateStore(strConst(""), acc);
        auto* sw = b->CreateSwitch(enumTag(v), endBB, (unsigned)ei.variants.size());
        for (size_t i = 0; i < ei.variants.size(); ++i) {
            auto* bb = newBB("enumstr." + ei.variants[i]);
            sw->addCase(llvm::cast<llvm::ConstantInt>(ci64((int64_t)i)), bb);
            b->SetInsertPoint(bb);
            TV str = branchStr([&] {
                TV r = lit(enumDisplay(v.t.name) + "." + ei.variants[i]);
                auto fields = enumFields(v, (int)i);
                if (!fields.empty()) {
                    r = cat(r, lit("("));
                    for (size_t f = 0; f < fields.size(); ++f) {
                        if (f) r = cat(r, lit(", "));
                        r = cat(r, toStr(fields[f]));
                    }
                    r = cat(r, lit(")"));
                }
                return r;
            });
            b->CreateStore(str.v, acc);
            b->CreateBr(endBB);
        }
        b->SetInsertPoint(endBB);
        return own(TV(b->CreateLoad(ptrTy(), acc), Ty::strT()));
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

    TV newArray(const Ty& elem, int64_t cap) {
        return own(TV(call("yen_array_new", ptrTy(), {i64(), i64()}, {ci64(sizeOf(elem)), ci64(cap)}),
                      Ty::arrayT(elem)));
    }

    // New array sharing (and retaining) a range of `arr`'s elements.
    TV arraySlice(const TV& arr, llvm::Value* st, llvm::Value* en, bool hasEnd) {
        const Ty& et = *arr.t.elem;
        return own(TV(call("yen_array_slice", ptrTy(), {ptrTy(), i64(), i64(), i64(), i8(), ptrTy()},
                           {arr.v, ci64(sizeOf(et)), st, en, llvm::ConstantInt::get(i8(), hasEnd),
                            retainSlotOrNull(et)}), arr.t));
    }

    // Address of element `idx` with a bounds check (negative index counts from the end).
    llvm::Value* elemPtr(const TV& arr, llvm::Value* idx) {
        llvm::Value* len = arrLen(arr.v);
        auto* bad = b->CreateICmpUGE(idx, len);
        auto* badBB = llvm::BasicBlock::Create(*ctx, "oob", cur->fn);
        auto* okBB = llvm::BasicBlock::Create(*ctx, "inb", cur->fn);
        b->CreateCondBr(bad, badBB, okBB, llvm::MDBuilder(*ctx).createBranchWeights(1, 1 << 20));
        b->SetInsertPoint(badBB);
        if (catchable()) {
            raise(own(TV(call("yen_bounds_msg", ptrTy(), {i64(), i64()}, {idx, len}), Ty::strT())));
        } else {
            auto* f = rt("yen_panic_bounds", llvm::Type::getVoidTy(*ctx), {i64(), i64(), i64()});
            f->setDoesNotReturn();
            b->CreateCall(f, {idx, len, lineConst()});
            b->CreateUnreachable();
        }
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
        TV v = take(implicitConvert(val, et, "push"));
        llvm::Value* slot = call("yen_array_push_slot", ptrTy(), {ptrTy(), i64()}, {arr.v, ci64(sizeOf(et))});
        b->CreateStore(v.v, slot);
    }

    // Runs `body` for each element. The element is retained for the
    // iteration (the body may modify the array) and per-iteration
    // temporaries are released before the next one.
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
        size_t mark = cur->temps.size();
        size_t savedFloor = cur->tempFloor;
        cur->tempFloor = mark;
        const Ty& et = *arr.t.elem;
        llvm::Value* p = b->CreateInBoundsGEP(llType(et), arrData(arr.v), idx);
        body(idx, loadShared(p, et));
        flushTemps(mark);
        cur->tempFloor = savedFloor;
        b->CreateStore(b->CreateAdd(idx, ci64(1)), idxA);
        b->CreateBr(condBB);
        b->SetInsertPoint(endBB);
    }

    // ======================================================================
    // MAPS ({string: V}, insertion-ordered hash maps)
    // ======================================================================
    llvm::Value* mapKey(const Expression* e) {
        TV k = emitExpr(e);
        if (k.t.k != Ty::Str) fail("map keys must be strings, found `" + k.t.str() + "`");
        return k.v;
    }

    llvm::Value* mapSlotOrPanic(const TV& m, const Expression* keyExpr) {
        if (catchable()) {
            llvm::Value* k = mapKey(keyExpr);
            markErrorLine();
            llvm::Value* r = call("yen_map_get_e", ptrTy(), {ptrTy(), ptrTy()}, {m.v, k});
            checkError();
            return r;
        }
        return call("yen_map_get_or_panic", ptrTy(), {ptrTy(), ptrTy(), i64()}, {m.v, mapKey(keyExpr), lineConst()});
    }

    // String to number conversion: a panic, or a catchable error.
    llvm::Value* parseNumber(llvm::Value* s, bool isFloat) {
        llvm::Type* t = isFloat ? (llvm::Type*)f64() : (llvm::Type*)i64();
        const char* base = isFloat ? "yen_str_to_f64" : "yen_str_to_i64";
        if (catchable()) {
            markErrorLine();
            llvm::Value* r = call(std::string(base) + "_e", t, {ptrTy()}, {s});
            checkError();
            return r;
        }
        return call(base, t, {ptrTy(), i64()}, {s, lineConst()});
    }

    llvm::Value* mapPutSlot(const TV& m, llvm::Value* key) {
        return call("yen_map_put_slot", ptrTy(), {ptrTy(), ptrTy()}, {m.v, key});
    }

    TV emitMapLiteral(const MapExpr* mp, const Ty* hint) {
        Ty mt = hint && hint->k == Ty::Map ? *hint : typeOfNow(mp);
        if (mt.k != Ty::Map || !mt.known()) {
            if (mp->pairs.empty()) fail("cannot infer the value type of `{}`; annotate it (e.g. `let m: {string: int} = {};`)");
            fail("cannot infer the type of this map literal (all values must have one type)");
        }
        TV m = own(TV(call("yen_map_new", ptrTy(), {i64()}, {ci64(sizeOf(*mt.elem))}), mt));
        for (auto& [k, v] : mp->pairs) {
            llvm::Value* key = mapKey(k.get());
            TV val = emitAs(v.get(), *mt.elem, "map value");
            storeReplacing(mapPutSlot(m, key), val);
        }
        return m;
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
        if (l.t.k == Ty::Class && r.t.k == Ty::Class) {
            std::string common = commonAncestor(l.t.name, r.t.name);
            if (common.empty()) fail("cannot compare `" + l.t.str() + "` with `" + r.t.str() + "`");
            auto& ci = fixedClass(common);
            if (ci.decl->isDataClass && l.t.name == r.t.name) {  // data classes compare by value
                llvm::Value* acc = b->getTrue();
                for (auto& f : ci.fields) {
                    Ty ft;
                    llvm::Value* pa = classFieldPtr(l, f, ft);
                    llvm::Value* pz = classFieldPtr(r, f, ft);
                    TV a(b->CreateLoad(llType(ft), pa), ft);
                    TV z(b->CreateLoad(llType(ft), pz), ft);
                    acc = b->CreateAnd(acc, emitEq(a, z, nullptr, nullptr));
                }
                return acc;
            }
            return b->CreateICmpEQ(l.v, r.v);  // identity
        }
        if (l.t != r.t) fail("cannot compare `" + l.t.str() + "` with `" + r.t.str() + "`");
        switch (l.t.k) {
            case Ty::Enum:
                if (enums[l.t.name].hasData) fail("`==` is not supported for enums with data; use match");
                return b->CreateICmpEQ(l.v, r.v);
            case Ty::Option: {
                // Equal when both None, or both Some with equal payloads.
                llvm::Value* ls = isGood(l);
                llvm::Value* rs = isGood(r);
                llvm::Value* sameTag = b->CreateICmpEQ(ls, rs);
                auto* entryBB = b->GetInsertBlock();
                auto* cmpBB = newBB("opteq.cmp");
                auto* endBB = newBB("opteq.end");
                b->CreateCondBr(b->CreateAnd(ls, rs), cmpBB, endBB);
                b->SetInsertPoint(cmpBB);
                llvm::Value* eq = emitEq(payload(l), payload(r), nullptr, nullptr);
                auto* cmpEnd = b->GetInsertBlock();
                b->CreateBr(endBB);
                b->SetInsertPoint(endBB);
                auto* phi = b->CreatePHI(i1(), 2);
                phi->addIncoming(sameTag, entryBB);
                phi->addIncoming(eq, cmpEnd);
                return phi;
            }
            case Ty::Bool: return b->CreateICmpEQ(l.v, r.v);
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
            case Ty::Ptr: return b->CreateICmpEQ(l.v, r.v);
            case Ty::Tuple: {
                if (l.t != r.t) fail("cannot compare `" + l.t.str() + "` with `" + r.t.str() + "`");
                llvm::Value* acc = b->getTrue();
                for (size_t i = 0; i < l.t.elems.size(); ++i) {
                    TV a(b->CreateExtractValue(l.v, {(unsigned)i}), l.t.elems[i]);
                    TV c(b->CreateExtractValue(r.v, {(unsigned)i}), l.t.elems[i]);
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
                    if (!(n->aboveI64 && hint->bits == 64 && !hint->sign)) checkIntRange(n->intValue, *hint);
                    return {llvm::ConstantInt::get(llType(*hint), (uint64_t)n->intValue, hint->sign), *hint};
                }
                if (n->aboveI64)
                    fail("literal `" + std::to_string((uint64_t)n->intValue) + "` does not fit in `int`; "
                         "use a `u64` (e.g. `let x: u64 = ...`)");
                return {ci64(n->intValue), Ty::intT()};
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
            if (hint && hint->k == Ty::Option && hint->known()) return noneOf(*hint);
            fail("cannot infer the type of `None`; give the variable or return a type (e.g. `Option<int>`)");
        }
        if (auto* bo = dynamic_cast<const BoolExpr*>(e)) return {b->getInt1(bo->value), Ty::boolT()};
        if (auto* is = dynamic_cast<const InterpolatedStringExpr*>(e)) return emitInterpolated(is);
        if (auto* in = dynamic_cast<const InputExpr*>(e)) {
            TV s = rtStr("yen_read_line", {ptrTy()}, {strConst(in->prompt)});
            if (in->type == "int") return {parseNumber(s.v, false), Ty::intT()};
            return s;
        }
        if (auto* v = dynamic_cast<const VariableExpr*>(e)) {
            VarRef r;
            if (lookupVar(v->name, r)) return loadVar(r, v->name);
            if (functions.count(v->name)) {
                Ty t = Ty::fnRefT(functions[v->name]);
                return {llvm::Constant::getNullValue(llType(t)), t};
            }
            fail("cannot find value `" + v->name + "` in this scope");
        }
        if (dynamic_cast<const ThisExpr*>(e)) {
            if (!cur->thisPtr) fail("`this` used outside of a method");
            if (classes.count(cur->structName)) return TV(cur->thisPtr, Ty::classT(cur->structName));
            return loadShared(cur->thisPtr, thisTypeOf(cur->structName), "this");
        }
        if (auto* is = dynamic_cast<const IsExpr*>(e)) return emitIs(is);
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
                    if (r.t.isInt())
                        return {intArith(BinaryOp::Sub, llvm::ConstantInt::get(r.v->getType(), 0), r.v, r.t), r.t};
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
            if (o.t.k == Ty::Tuple) {
                if (!isIntLiteral(ix->indexExpr.get())) fail("a tuple index must be a constant, e.g. `t[0]` or `t.0`");
                size_t i = tupleIndex(o.t, std::to_string(intLiteralValue(ix->indexExpr.get())));
                TV el(b->CreateExtractValue(o.v, {(unsigned)i}), o.t.elems[i]);
                retainValue(el);
                return own(el);
            }
            if (o.t.k == Ty::Map) {
                return loadShared(mapSlotOrPanic(o, ix->indexExpr.get()), *o.t.elem);
            }
            if (o.t.k == Ty::Array) {
                return loadShared(elemPtr(o, indexValue(ix->indexExpr.get())), *o.t.elem);
            }
            if (o.t.k == Ty::Str) {
                llvm::Value* idx = indexValue(ix->indexExpr.get());
                return rtStr("yen_str_char_at", {ptrTy(), i64(), i64()}, {o.v, idx, lineConst()});
            }
            fail("cannot index into a value of type `" + o.t.str() + "`");
        }
        if (auto* sl = dynamic_cast<const SliceExpr*>(e)) {
            TV o = emitExpr(sl->object.get());
            llvm::Value* st = sl->start ? indexValue(sl->start.get()) : ci64(0);
            llvm::Value* en = sl->end ? indexValue(sl->end.get()) : ci64(0);
            llvm::Value* has = llvm::ConstantInt::get(i8(), sl->end ? 1 : 0);
            if (o.t.k == Ty::Str)
                return rtStr("yen_str_slice", {ptrTy(), i64(), i64(), i8()}, {o.v, st, en, has});
            if (o.t.k == Ty::Array) return arraySlice(o, st, en, sl->end != nullptr);
            fail("cannot slice a value of type `" + o.t.str() + "`");
        }
        if (auto* g = dynamic_cast<const GetExpr*>(e)) {
            if (auto* ov = dynamic_cast<const VariableExpr*>(g->object.get())) {
                VarRef dummy;
                if (enums.count(ov->name) && !lookupVar(ov->name, dummy))
                    return emitEnumCtor(ov->name, g->name, nullptr, hint);
                if (classes.count(ov->name) && !lookupVar(ov->name, dummy)) {
                    VarRef st;
                    if (!lookupVar(ov->name + "." + g->name, st))
                        fail("class `" + ov->name + "` has no static field `" + g->name + "`");
                    return loadVar(st, g->name);
                }
            }
            if (typeOfNow(g->object.get()).k == Ty::Class) {
                TV obj = emitExpr(g->object.get());
                if (classes[obj.t.name].fieldIndex(g->name) < 0) {
                    auto acc = findAccessor(obj.t.name, g->name, false);
                    if (!acc.second) fail("class `" + obj.t.name + "` has no field or getter `" + g->name + "`");
                    return callInstance(acc.second, acc.first, obj.v, {});
                }
                Ty ft;
                llvm::Value* p = classFieldPtr(obj, g->name, ft);
                return loadShared(p, ft, g->name);
            }
            auto lv = emitLValue(g->object.get());
            if (lv.t.k == Ty::Enum && enums[lv.t.name].hasData) {
                // Field of a variant: checked at runtime, like an unwrap.
                auto& ei = enums[lv.t.name];
                int found = -1, fidx = -1;
                for (size_t v = 0; v < ei.fieldNames.size(); ++v)
                    for (size_t f = 0; f < ei.fieldNames[v].size(); ++f)
                        if (ei.fieldNames[v][f] == g->name) {
                            if (found >= 0) fail("field `" + g->name + "` exists in several variants of `" +
                                                 lv.t.name + "`; use match");
                            found = (int)v; fidx = (int)f;
                        }
                if (found < 0) fail("enum `" + lv.t.name + "` has no field `" + g->name + "`");
                TV val(b->CreateLoad(llType(lv.t), lv.ptr), lv.t);
                panicIf(b->CreateICmpNE(enumTag(val), ci64(found)),
                        "field `" + g->name + "` read from a `" + lv.t.name + "` that is not `" + lv.t.name + "." +
                        ei.variants[found] + "`");
                TV fv = enumFields(val, found)[fidx];
                retainValue(fv);
                return own(fv);
            }
            if (lv.t.k == Ty::Struct) {
                auto& si = structInfo(lv.t.name);
                int idx = si.fieldIndex(g->name);
                if (idx < 0) fail("struct `" + lv.t.name + "` has no field `" + g->name + "`");
                return loadShared(b->CreateStructGEP(si.llty, lv.ptr, idx), si.types[idx], g->name);
            }
            if (lv.t.k == Ty::Tuple) {
                size_t idx = tupleIndex(lv.t, g->name);
                return loadShared(b->CreateStructGEP(llType(lv.t), lv.ptr, (unsigned)idx), lv.t.elems[idx]);
            }
            if ((lv.t.k == Ty::Array || lv.t.k == Ty::Str) && (g->name == "length" || g->name == "len")) {
                TV o(b->CreateLoad(llType(lv.t), lv.ptr), lv.t);
                return builtinMethod(o, g->name, {}, nullptr);
            }
            fail("no field `" + g->name + "` on type `" + lv.t.str() + "`");
        }
        if (auto* tu = dynamic_cast<const TupleExpr*>(e)) {
            std::vector<TV> vs;
            std::vector<Ty> ts;
            for (size_t i = 0; i < tu->elements.size(); ++i) {
                const Ty* eh = hint && hint->k == Ty::Tuple && i < hint->elems.size() ? &hint->elems[i] : nullptr;
                TV v = eh ? emitAs(tu->elements[i].get(), *eh, "tuple element") : emitExpr(tu->elements[i].get());
                if (v.t.k == Ty::Void) fail("a tuple element has no value");
                vs.push_back(take(v));
                ts.push_back(v.t);
            }
            Ty t = Ty::tupleT(ts);
            llvm::Value* agg = llvm::UndefValue::get(llType(t));
            for (size_t i = 0; i < vs.size(); ++i) agg = b->CreateInsertValue(agg, vs[i].v, {(unsigned)i});
            return own(TV(agg, t));
        }
        if (auto* p = dynamic_cast<const PipeExpr*>(e)) {
            auto* fv = dynamic_cast<const VariableExpr*>(p->function.get());
            if (!fv) fail("the right side of `|>` must be a function name in yenc");
            std::vector<TV> args{emitExpr(p->value.get())};
            return callNamed(fv->name, args, nullptr);
        }
        if (auto* c = dynamic_cast<const CallExpr*>(e)) return emitCall(c, hint);
        if (auto* lam = dynamic_cast<const LambdaExpr*>(e)) return emitLambda(lam);
        if (auto* tr = dynamic_cast<const TryExpr*>(e)) return emitTry(tr);
        if (auto* nc = dynamic_cast<const NullCoalesceExpr*>(e)) return emitCoalesce(nc);
        if (auto* mp = dynamic_cast<const MapExpr*>(e)) return emitMapLiteral(mp, hint);
        if (dynamic_cast<const RangeExpr*>(e))
            fail("ranges can only be used in `for` loops in yenc");
        fail("this expression is not supported by yenc yet");
    }

    static bool isNoneLiteral(const Expression* e) {
        auto* l = dynamic_cast<const LiteralExpr*>(e);
        return l && l->value.holds_alternative<std::monostate>();
    }

    TV emitBinary(const BinaryExpr* bin, const Ty* hint) {
        BinaryOp op = bin->op;
        if (op == BinaryOp::Add && typeOfNow(bin).k == Ty::Str && !hasUserAdd(bin)) {
            std::vector<const Expression*> ops;
            stringAddPieces(bin, ops);
            bool anyInt = false;
            for (auto* o : ops) {
                Ty t = typeOfNow(o);
                auto* c = dynamic_cast<const CallExpr*>(o);
                anyInt = anyInt || (t.isInt() && t.sign) || (c && dynamic_cast<const VariableExpr*>(c->callee.get()) &&
                                                         static_cast<const VariableExpr*>(c->callee.get())->name == "str");
            }
            if (ops.size() > 2 || anyInt) {
                std::vector<TV> pieces;
                bool stack = false;
                for (auto* o : ops) pieces.push_back(pieceStr(o, stack));
                return catN(pieces, stack);
            }
        }
        if ((op == BinaryOp::Equal || op == BinaryOp::NotEqual) &&
            (isNoneLiteral(bin->left.get()) || isNoneLiteral(bin->right.get()))) {
            const Expression* other = isNoneLiteral(bin->left.get()) ? bin->right.get() : bin->left.get();
            TV o = emitExpr(other);
            if (o.t.k != Ty::Option) fail("only an Option can be compared with `None`, found `" + o.t.str() + "`");
            llvm::Value* some = isGood(o);
            return {op == BinaryOp::Equal ? b->CreateNot(some) : some, Ty::boolT()};
        }
        if (op == BinaryOp::And || op == BinaryOp::Or) {
            TV l = emitExpr(bin->left.get());
            llvm::Value* lb = toBool(l, "operand of `&&`/`||`");
            llvm::BasicBlock* lhsBB = b->GetInsertBlock();
            auto* rhsBB = llvm::BasicBlock::Create(*ctx, op == BinaryOp::And ? "and.rhs" : "or.rhs", cur->fn);
            auto* endBB = llvm::BasicBlock::Create(*ctx, "logic.end", cur->fn);
            if (op == BinaryOp::And) b->CreateCondBr(lb, rhsBB, endBB);
            else b->CreateCondBr(lb, endBB, rhsBB);
            b->SetInsertPoint(rhsBB);
            size_t mark = cur->temps.size();
            llvm::Value* rb = toBool(emitExpr(bin->right.get()), "operand of `&&`/`||`");
            flushTemps(mark);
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

    // Integer add/sub/mul: wraps in release builds, panics on overflow when
    // overflow checks are on (like Rust debug builds).
    llvm::Value* intArith(BinaryOp op, llvm::Value* l, llvm::Value* r, const Ty& t) {
        if (!overflowChecks) {
            if (op == BinaryOp::Add) return b->CreateAdd(l, r);
            if (op == BinaryOp::Sub) return b->CreateSub(l, r);
            return b->CreateMul(l, r);
        }
        llvm::Intrinsic::ID id;
        const char* what;
        if (op == BinaryOp::Add) { id = t.sign ? llvm::Intrinsic::sadd_with_overflow : llvm::Intrinsic::uadd_with_overflow; what = "add"; }
        else if (op == BinaryOp::Sub) { id = t.sign ? llvm::Intrinsic::ssub_with_overflow : llvm::Intrinsic::usub_with_overflow; what = "subtract"; }
        else { id = t.sign ? llvm::Intrinsic::smul_with_overflow : llvm::Intrinsic::umul_with_overflow; what = "multiply"; }
        auto* f = llvm::Intrinsic::getDeclaration(mod.get(), id, {l->getType()});
        llvm::Value* res = b->CreateCall(f, {l, r});
        panicIf(b->CreateExtractValue(res, {1}), std::string("attempt to ") + what + " with overflow (`" + t.str() + "`)");
        return b->CreateExtractValue(res, {0});
    }

    TV binaryValues(BinaryOp op, TV l, TV r, const Expression* le, const Expression* re) {
        std::string owner;
        if (const FunctionStmt* uo = userOperator(l.t, op, owner)) {
            TV res;
            if (l.t.k == Ty::Class) res = callClassMethod(l, dunderFor(op), {r});
            else res = callInstance(uo, owner, pinToSlot(l), {r});
            if (op == BinaryOp::NotEqual) return {b->CreateNot(toBool(res, "`__eq` result")), Ty::boolT()};
            return res;
        }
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
        if (op == BinaryOp::Add && l.t.k == Ty::Array && r.t.k == Ty::Array) {
            if (*l.t.elem != *r.t.elem) fail("cannot concatenate `" + l.t.str() + "` and `" + r.t.str() + "`");
            const Ty& et = *l.t.elem;
            return own(TV(call("yen_array_concat", ptrTy(), {ptrTy(), ptrTy(), i64(), ptrTy()},
                               {l.v, r.v, ci64(sizeOf(et)), retainSlotOrNull(et)}), l.t));
        }
        if (op == BinaryOp::Add && (l.t.k == Ty::Str || r.t.k == Ty::Str))
            return cat(toStr(l), toStr(r));
        if (op == BinaryOp::Mul && l.t.k == Ty::Str && r.t.isInt())
            return rtStr("yen_str_repeat", {ptrTy(), i64()}, {l.v, intCast(r.v, r.t, Ty::intT())});
        if (!l.t.isNum() || !r.t.isNum())
            fail("unsupported operand types for binary operator: `" + l.t.str() + "` and `" + r.t.str() + "`");
        Ty t = unifyNumeric(l.t, r.t, isIntLiteral(le), isIntLiteral(re), true);
        l = numCast(l, t);
        r = numCast(r, t);
        bool fl = t.isFloat();
        switch (op) {
            case BinaryOp::Add: return {fl ? b->CreateFAdd(l.v, r.v) : intArith(op, l.v, r.v, t), t};
            case BinaryOp::Sub: return {fl ? b->CreateFSub(l.v, r.v) : intArith(op, l.v, r.v, t), t};
            case BinaryOp::Mul: return {fl ? b->CreateFMul(l.v, r.v) : intArith(op, l.v, r.v, t), t};
            case BinaryOp::Div:
            case BinaryOp::Mod: {
                if (fl) return {op == BinaryOp::Div ? b->CreateFDiv(l.v, r.v) : b->CreateFRem(l.v, r.v), t};
                if (!llvm::isa<llvm::ConstantInt>(r.v) || llvm::cast<llvm::ConstantInt>(r.v)->isZero())
                    panicIf(b->CreateICmpEQ(r.v, llvm::ConstantInt::get(r.v->getType(), 0)),
                            op == BinaryOp::Div ? "attempt to divide by zero"
                                                : "attempt to calculate the remainder with a divisor of zero");
                // MIN / -1 overflows (undefined behavior in LLVM): always checked.
                if (t.sign && (!llvm::isa<llvm::ConstantInt>(r.v) || llvm::cast<llvm::ConstantInt>(r.v)->isMinusOne())) {
                    auto* minV = llvm::ConstantInt::get(*ctx, llvm::APInt::getSignedMinValue(t.bits));
                    panicIf(b->CreateAnd(b->CreateICmpEQ(l.v, minV),
                                         b->CreateICmpEQ(r.v, llvm::ConstantInt::get(r.v->getType(), -1, true))),
                            op == BinaryOp::Div ? "attempt to divide with overflow"
                                                : "attempt to calculate the remainder with overflow");
                }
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
                    default: {
                        // Shift amounts >= the bit width: panic with checks, else mask (Rust semantics).
                        auto* width = llvm::ConstantInt::get(r.v->getType(), t.bits);
                        llvm::Value* amt = r.v;
                        if (overflowChecks) {
                            panicIf(b->CreateICmpUGE(r.v, width), op == BinaryOp::Shl ? "attempt to shift left with overflow"
                                                                                       : "attempt to shift right with overflow");
                        } else {
                            amt = b->CreateAnd(r.v, llvm::ConstantInt::get(r.v->getType(), t.bits - 1));
                        }
                        if (op == BinaryOp::Shl) return {b->CreateShl(l.v, amt), t};
                        return {t.sign ? b->CreateAShr(l.v, amt) : b->CreateLShr(l.v, amt), t};
                    }
                }
            }
            default: break;
        }
        fail("unsupported binary operator");
    }

    llvm::Value* emitContains(const TV& coll, const TV& item) {
        if (coll.t.k == Ty::Map) {
            if (item.t.k != Ty::Str) fail("map keys are strings");
            llvm::Value* p = call("yen_map_get", ptrTy(), {ptrTy(), ptrTy()}, {coll.v, item.v});
            return b->CreateICmpNE(p, llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(*ctx)));
        }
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
        // Each branch yields +1 and releases its own temporaries.
        b->SetInsertPoint(thenBB);
        size_t mark = cur->temps.size();
        TV a = want.known() ? emitAs(t->thenExpr.get(), want, "ternary branch") : emitExpr(t->thenExpr.get());
        a = take(a);
        flushTemps(mark);
        auto* aEnd = b->GetInsertBlock();
        b->CreateBr(endBB);
        b->SetInsertPoint(elseBB);
        TV z = take(emitAs(t->elseExpr.get(), a.t, "ternary branch"));
        flushTemps(mark);
        auto* zEnd = b->GetInsertBlock();
        b->CreateBr(endBB);
        b->SetInsertPoint(endBB);
        auto* phi = b->CreatePHI(llType(a.t), 2);
        phi->addIncoming(a.v, aEnd);
        phi->addIncoming(z.v, zEnd);
        return own(TV(phi, a.t));
    }

    TV emitCast(const CastExpr* c) {
        Ty to = parseType(c->targetType);
        // Explicit casts wrap/truncate like Rust's `as` (300 as u8 == 44).
        TV v = emitExpr(c->expression.get());
        return castValue(v, to);
    }

    TV castValue(const TV& v, const Ty& to) {
        if (v.t == to) return v;
        if (to.k == Ty::Str) return toStr(v);
        if (v.t.isNum() && to.isNum()) return numCast(v, to);
        if (v.t.k == Ty::Bool && to.isNum()) return numCast(TV(b->CreateZExt(v.v, i8()), Ty::intT(8, false)), to);
        if (v.t.k == Ty::Enum && to.isInt()) return numCast(TV(v.v, Ty::intT()), to);
        if (v.t.isNum() && to.k == Ty::Bool) return {toBool(v.t.isFloat() ? numCast(v, Ty::intT()) : v, "cast"), to};
        if (v.t.k == Ty::Str && to.isInt())
            return numCast(TV(parseNumber(v.v, false), Ty::intT()), to);
        if (v.t.k == Ty::Str && to.isFloat())
            return numCast(TV(parseNumber(v.v, true), Ty::floatT()), to);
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
        TV a = newArray(elem, (int64_t)li->elements.size());
        for (auto& el : li->elements) {
            if (auto* sp = dynamic_cast<const SpreadExpr*>(el.get())) {
                // [...xs]: append a copy of every element
                TV src = emitExpr(sp->expression.get(), &a.t);
                if (src.t.k != Ty::Array || *src.t.elem != elem)
                    fail("cannot spread `" + src.t.str() + "` into `" + a.t.str() + "`");
                call("yen_array_extend", llvm::Type::getVoidTy(*ctx), {ptrTy(), ptrTy(), i64(), ptrTy()},
                     {a.v, src.v, ci64(sizeOf(elem)), retainSlotOrNull(elem)});
                continue;
            }
            arrPush(a, emitAs(el.get(), elem, "array element"));
        }
        return a;
    }

    TV emitInterpolated(const InterpolatedStringExpr* is) {
        auto& parts = interpParts(is);
        std::vector<TV> pieces;
        bool stack = false;
        for (auto& [text, expr] : parts) {
            if (!expr && text.empty()) continue;
            pieces.push_back(expr ? pieceStr(expr.get(), stack) : lit(text));
        }
        return catN(pieces, stack);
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

    // ---- lvalues. `owningRoot` is false when the place lives inside a
    // borrowed variable (parameter, capture, pattern binding).
    // container: the array or map whose storage holds `ptr`, if any
    struct LV {
        llvm::Value* ptr; Ty t; bool owningRoot = true; std::string rootName;
        llvm::Value* container = nullptr;
    };

    LV emitLValue(const Expression* e) {
        if (auto* v = dynamic_cast<const VariableExpr*>(e)) {
            VarRef r;
            if (lookupVar(v->name, r)) return {r.ptr, r.t, r.owning, v->name};
            fail("cannot find value `" + v->name + "` in this scope");
        }
        if (dynamic_cast<const ThisExpr*>(e)) {
            if (!cur->thisPtr) fail("`this` used outside of a method");
            if (classes.count(cur->structName)) {
                Ty ct = Ty::classT(cur->structName);
                return {pinToSlot(TV(cur->thisPtr, ct)), ct, true, "this"};
            }
            return {cur->thisPtr, thisTypeOf(cur->structName), true, "this"};
        }
        if (auto* g = dynamic_cast<const GetExpr*>(e)) {
            bool isEnum = false;
            if (auto* ov = dynamic_cast<const VariableExpr*>(g->object.get())) {
                VarRef dummy;
                isEnum = enums.count(ov->name) && !lookupVar(ov->name, dummy);
            }
            if (!isEnum && typeOfNow(g->object.get()).k == Ty::Class) {
                TV obj = emitExpr(g->object.get());
                Ty ft;
                llvm::Value* p = classFieldPtr(obj, g->name, ft);
                return {p, ft, true, ""};  // objects are shared: their fields are always writable
            }
            if (!isEnum) {
                LV base = emitLValue(g->object.get());
                if (base.t.k == Ty::Struct) {
                    auto& si = structInfo(base.t.name);
                    int idx = si.fieldIndex(g->name);
                    if (idx < 0) fail("struct `" + base.t.name + "` has no field `" + g->name + "`");
                    return {b->CreateStructGEP(si.llty, base.ptr, idx), si.types[idx], base.owningRoot, base.rootName,
                            base.container};
                }
                if (base.t.k == Ty::Tuple) {
                    size_t idx = tupleIndex(base.t, g->name);
                    return {b->CreateStructGEP(llType(base.t), base.ptr, (unsigned)idx), base.t.elems[idx],
                            base.owningRoot, base.rootName, base.container};
                }
                fail("no field `" + g->name + "` on type `" + base.t.str() + "`");
            }
        }
        if (auto* ix = dynamic_cast<const IndexExpr*>(e)) {
            TV o = emitExpr(ix->listExpr.get());
            if (o.t.k == Ty::Map) return {mapSlotOrPanic(o, ix->indexExpr.get()), *o.t.elem, true, "", o.v};
            if (o.t.k == Ty::Array) return {elemPtr(o, indexValue(ix->indexExpr.get())), *o.t.elem, true, "", o.v};
            if (o.t.k == Ty::Str) fail("strings are immutable; build a new string instead");
        }
        TV v = emitExpr(e);
        if (v.t.k == Ty::Void) fail("expression has no value");
        return {pinToSlot(v), v.t};
    }

    // ======================================================================
    // OPTION / RESULT / ENUM VALUES
    // ======================================================================
    llvm::BasicBlock* newBB(const std::string& name) { return llvm::BasicBlock::Create(*ctx, name, cur->fn); }

    TV noneOf(const Ty& opt) { return {llvm::Constant::getNullValue(llType(opt)), opt}; }
    // Constructors move their payload in and return an owned temporary.
    TV someOf(const Ty& opt, const TV& v) {
        llvm::Value* agg = llvm::Constant::getNullValue(llType(opt));
        agg = b->CreateInsertValue(agg, b->getTrue(), {0});
        TV p = take(implicitConvert(v, *opt.elem, "Some(...)"));
        return own(TV(b->CreateInsertValue(agg, p.v, {1}), opt));
    }
    TV okOf(const Ty& res, const TV& v) {
        llvm::Value* agg = llvm::Constant::getNullValue(llType(res));
        agg = b->CreateInsertValue(agg, b->getTrue(), {0});
        TV p = take(implicitConvert(v, *res.elem, "Ok(...)"));
        return own(TV(b->CreateInsertValue(agg, p.v, {1}), res));
    }
    TV errOf(const Ty& res, const TV& e) {
        llvm::Value* agg = llvm::Constant::getNullValue(llType(res));
        TV p = take(implicitConvert(e, *res.err, "Err(...)"));
        return own(TV(b->CreateInsertValue(agg, p.v, {2}), res));
    }
    llvm::Value* isGood(const TV& v) { return b->CreateExtractValue(v.v, {0}); }  // Some / Ok
    TV payload(const TV& v) { return {b->CreateExtractValue(v.v, {1}), *v.t.elem}; }
    TV errPayload(const TV& v) { return {b->CreateExtractValue(v.v, {2}), *v.t.err}; }

    llvm::Value* enumTag(const TV& v) {
        return enums[v.t.name].hasData ? b->CreateExtractValue(v.v, {0}) : v.v;
    }

    TV makeEnumValue(const std::string& en, int idx, const std::vector<TV>& fields) {
        auto& ei = enums[en];
        Ty t = Ty::enumT(en);
        if (!ei.hasData) return {ci64(idx), t};
        auto* tmp = entryAlloca(ei.llty, "variant");
        b->CreateStore(llvm::Constant::getNullValue(ei.llty), tmp);
        b->CreateStore(ci64(idx), b->CreateStructGEP(ei.llty, tmp, 0));
        if (!fields.empty()) {
            llvm::Value* agg = llvm::UndefValue::get(ei.variantTys[idx]);
            for (size_t i = 0; i < fields.size(); ++i)
                agg = b->CreateInsertValue(agg, take(fields[i]).v, {(unsigned)i});
            b->CreateStore(agg, b->CreateStructGEP(ei.llty, tmp, 1));
        }
        return own(TV(b->CreateLoad(ei.llty, tmp), t));
    }

    std::vector<TV> enumFields(const TV& v, int idx) {
        auto& ei = enums[v.t.name];
        std::vector<TV> out;
        if (!ei.hasData || ei.fieldTypes[idx].empty()) return out;
        auto* tmp = entryAlloca(ei.llty, "variant");
        b->CreateStore(v.v, tmp);
        llvm::Value* st = b->CreateLoad(ei.variantTys[idx], b->CreateStructGEP(ei.llty, tmp, 1));
        for (size_t i = 0; i < ei.fieldTypes[idx].size(); ++i)
            out.push_back({b->CreateExtractValue(st, {(unsigned)i}), ei.fieldTypes[idx][i]});
        return out;
    }

    TV emitEnumCtor(const std::string& enIn, const std::string& variant, const CallExpr* c, const Ty* hint = nullptr) {
        std::string en = enIn;
        if (enums[en].generic) {
            std::vector<Ty> argTys;
            if (c) {
                Env env = envFromCurrent();
                for (auto& a : c->arguments) argTys.push_back(inferExpr(a.get(), env));
            }
            en = enumCtorName(en, variant, c, argTys, hint, true);
        }
        auto& ei = enums[en];
        int idx = ei.variantIndex(variant);
        if (idx < 0) fail("enum `" + en + "` has no variant `" + variant + "`");
        size_t n = ei.hasData ? ei.fieldTypes[idx].size() : 0;
        if (!c) {
            if (n) fail("`" + en + "." + variant + "` needs its data: `" + en + "." + variant + "(...)`");
            return makeEnumValue(en, idx, {});
        }
        if (c->arguments.size() != n)
            fail("`" + en + "." + variant + "` takes " + std::to_string(n) + " value(s), got " +
                 std::to_string(c->arguments.size()));
        std::vector<const Expression*> slots(n, nullptr);
        size_t pos = 0;
        for (size_t i = 0; i < c->arguments.size(); ++i) {
            std::string nm = i < c->argumentNames.size() ? c->argumentNames[i] : "";
            if (nm.empty()) { slots[pos++] = c->arguments[i].get(); continue; }
            size_t k = 0;
            while (k < n && ei.fieldNames[idx][k] != nm) ++k;
            if (k == n) fail("variant `" + en + "." + variant + "` has no field `" + nm + "`");
            slots[k] = c->arguments[i].get();
        }
        std::vector<TV> vals;
        for (size_t i = 0; i < n; ++i) {
            if (!slots[i]) fail("missing field `" + ei.fieldNames[idx][i] + "` for `" + en + "." + variant + "`");
            vals.push_back(emitAs(slots[i], ei.fieldTypes[idx][i], "field `" + ei.fieldNames[idx][i] + "`"));
        }
        return makeEnumValue(en, idx, vals);
    }

    // Some(x) / Ok(x) / Err(e), typed from the expected type when available.
    TV emitWrapCtor(const std::string& ctor, const CallExpr* c, const Ty* hint) {
        if (c->arguments.size() != 1) fail("`" + ctor + "` takes exactly one value");
        const Expression* arg = c->arguments[0].get();
        if (ctor == "Some") {
            if (hint && hint->k == Ty::Option && hint->elem->known())
                return someOf(*hint, emitAs(arg, *hint->elem, "Some(...)"));
            TV v = emitExpr(arg);
            return someOf(Ty::optionT(v.t), v);
        }
        Ty want = hint && hint->k == Ty::Result ? *hint : typeOfNow(c);
        if (want.k != Ty::Result || !want.known())
            fail("cannot infer the full type of `" + ctor + "(...)`; annotate the return or variable type "
                 "(e.g. `-> Result<int, string>`)");
        if (ctor == "Ok") return okOf(want, emitAs(arg, *want.elem, "Ok(...)"));
        return errOf(want, emitAs(arg, *want.err, "Err(...)"));
    }

    TV emitTry(const TryExpr* tr) {
        TV v = emitExpr(tr->expression.get());
        if (v.t.k != Ty::Option && v.t.k != Ty::Result)
            fail("`?` needs an Option or Result, found `" + v.t.str() + "`");
        if (!cur || cur->isMain)
            fail("`?` can only be used inside a function that returns Option or Result");
        if (v.t.k == Ty::Option && cur->ret.k != Ty::Option)
            fail("`?` on an Option needs `" + cur->displayName + "` to return an Option (it returns `" + cur->ret.str() + "`)");
        if (v.t.k == Ty::Result && (cur->ret.k != Ty::Result || *cur->ret.err != *v.t.err))
            fail("`?` on `" + v.t.str() + "` needs `" + cur->displayName + "` to return Result<_, " + v.t.err->str() +
                 "> (it returns `" + cur->ret.str() + "`)");
        auto* okBB = newBB("try.ok");
        auto* failBB = newBB("try.fail");
        b->CreateCondBr(isGood(v), okBB, failBB, llvm::MDBuilder(*ctx).createBranchWeights(1 << 20, 1));
        b->SetInsertPoint(failBB);
        size_t mark = cur->temps.size();
        TV early = v.t.k == Ty::Option ? noneOf(cur->ret) : take(errOf(cur->ret, errPayload(v)));
        cur->temps.resize(mark);
        emitReturnPath(early);
        b->SetInsertPoint(okBB);
        return payload(v);
    }

    TV emitCoalesce(const NullCoalesceExpr* nc) {
        if (isNoneLiteral(nc->left.get())) return emitExpr(nc->right.get());
        TV l = emitExpr(nc->left.get());
        if (l.t.k != Ty::Option && l.t.k != Ty::Result)
            fail("`??` needs an Option or Result on the left, found `" + l.t.str() + "`");
        auto* okBB = newBB("coalesce.some");
        auto* elseBB = newBB("coalesce.none");
        auto* endBB = newBB("coalesce.end");
        b->CreateCondBr(isGood(l), okBB, elseBB);
        b->SetInsertPoint(okBB);
        TV a = take(payload(l));
        auto* aEnd = b->GetInsertBlock();
        b->CreateBr(endBB);
        b->SetInsertPoint(elseBB);
        size_t mark = cur->temps.size();
        TV z = take(emitAs(nc->right.get(), a.t, "`??` default"));
        flushTemps(mark);
        auto* zEnd = b->GetInsertBlock();
        b->CreateBr(endBB);
        b->SetInsertPoint(endBB);
        auto* phi = b->CreatePHI(llType(a.t), 2);
        phi->addIncoming(a.v, aEnd);
        phi->addIncoming(z.v, zEnd);
        return own(TV(phi, a.t));
    }

    // ======================================================================
    // CLOSURES & FUNCTION VALUES
    // ======================================================================
    TV emitLambda(const LambdaExpr* lam) {
        Ty t = closureType(lam, [&](const std::string& n) -> Ty {
            if (n == "this") return cur && cur->thisPtr ? thisTypeOf(cur->structName) : Ty::unknown();
            Var* v = lookupLocal(n);
            return v ? v->t : Ty::unknown();
        });
        llvm::Value* agg = llvm::Constant::getNullValue(llType(t));
        for (size_t i = 0; i < t.clo->names.size(); ++i) {
            Var* v = lookupLocal(t.clo->names[i]);
            TV cap = take(TV(b->CreateLoad(llType(v->t), v->ptr), v->t));  // the closure keeps a reference
            agg = b->CreateInsertValue(agg, cap.v, {(unsigned)i});
        }
        // Without parameters the body has one possible typing: check it now.
        if (lam->parameters.empty()) getLambdaInstance(t, {});
        return own(TV(agg, t));
    }

    // Leaves the current function: `v` must already be +1 (or a non-RC
    // value). Releases every pending temporary and every scope's variables.
    void emitReturnPath(const TV& v) {
        emitReleaseTempsAbove(0);
        unwindTo(0);
        if (terminated()) return;
        if (cur->isMain) b->CreateRet(b->getInt32(0));
        else if (cur->ret.k == Ty::Void || !v.v) b->CreateRetVoid();
        else b->CreateRet(v.v);
    }

    // Does `s` reassign `name` or set one of its fields? Such parameters get
    // their own reference so the caller's value is never changed or freed.
    static std::string placeRoot(const Expression* e) {
        if (auto* v = dynamic_cast<const VariableExpr*>(e)) return v->name;
        if (auto* g = dynamic_cast<const GetExpr*>(e)) return placeRoot(g->object.get());
        return "";
    }

    static bool mutatesVar(const Statement* s, const std::string& name) {
        if (!s) return false;
        if (auto* x = dynamic_cast<const SelectStmt*>(s)) {
            for (auto& a : x->arms) if (mutatesVar(a.body.get(), name)) return true;
            return false;
        }
        if (auto* x = dynamic_cast<const AssignStmt*>(s)) return x->name == name;
        if (auto* x = dynamic_cast<const CompoundAssignStmt*>(s)) return x->name == name;
        if (auto* x = dynamic_cast<const IncrementStmt*>(s)) return x->name == name;
        if (auto* x = dynamic_cast<const SetStmt*>(s)) return placeRoot(x->object.get()) == name;
        if (auto* x = dynamic_cast<const BlockStmt*>(s)) {
            for (auto& st : x->statements) if (mutatesVar(st.get(), name)) return true;
            return false;
        }
        if (auto* x = dynamic_cast<const IfStmt*>(s))
            return mutatesVar(x->thenBranch.get(), name) || mutatesVar(x->elseBranch.get(), name);
        if (auto* x = dynamic_cast<const WhileStmt*>(s)) return mutatesVar(x->body.get(), name);
        if (auto* x = dynamic_cast<const DoWhileStmt*>(s)) return mutatesVar(x->body.get(), name);
        if (auto* x = dynamic_cast<const LoopStmt*>(s)) return mutatesVar(x->body.get(), name);
        if (auto* x = dynamic_cast<const ForStmt*>(s)) return mutatesVar(x->body.get(), name);
        if (auto* x = dynamic_cast<const RepeatStmt*>(s)) return mutatesVar(x->body.get(), name);
        if (auto* x = dynamic_cast<const DeferStmt*>(s)) return mutatesVar(x->statement.get(), name);
        if (auto* x = dynamic_cast<const MatchStmt*>(s)) {
            for (auto& arm : x->arms) if (mutatesVar(arm.body.get(), name)) return true;
            return false;
        }
        if (auto* x = dynamic_cast<const SwitchStmt*>(s)) {
            for (auto& c : x->cases) if (mutatesVar(c.second.get(), name)) return true;
            return mutatesVar(x->defaultCase.get(), name);
        }
        return false;
    }

    // Boxes a closure or a named function as a fn(...) value.
    std::map<std::string, llvm::Function*> fnThunks, fnDrops;
    TV boxFunction(const TV& v, const Ty& ft) {
        std::vector<llvm::Type*> lps{ptrTy()};
        for (auto& p : ft.elems) lps.push_back(llType(p));
        const Ty& want = *ft.elem;
        auto* thunkTy = llvm::FunctionType::get(llType(want), lps, false);
        auto nullp = llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(*ctx));
        if (v.t.k == Ty::FnRef) {
            FnInstance& inst = getInstance(v.t.fn, "", false, ft.elems);
            if (!(inst.ret == want) && !(want.k == Ty::Void))
                fail("function `" + v.t.fn->name + "` returns `" + inst.ret.str() + "`, expected `" + want.str() + "`");
            std::string key = "fnref." + v.t.fn->name + ft.str();
            llvm::Function*& thunk = fnThunks[key];
            if (!thunk) {
                llvm::Function* target = inst.fn;
                Ty instRet = inst.ret;
                bool throws = inst.throws;
                thunk = freshFn("yen.thunk." + key, thunkTy, [&](llvm::Function* fn) {
                    cur->ret = want;
                    std::vector<llvm::Value*> as;
                    for (size_t i = 0; i < ft.elems.size(); ++i) as.push_back(fn->getArg((unsigned)i + 1));
                    llvm::Value* r = b->CreateCall(target, as);
                    if (throws) checkError();
                    if (want.k == Ty::Void) {
                        if (instRet.k != Ty::Void && hasRC(instRet)) releaseValue(TV(r, instRet));
                        popScope();
                        b->CreateRetVoid();
                    } else {
                        popScope();
                        b->CreateRet(r);
                    }
                });
            }
            llvm::Value* box = call("yen_obj_alloc", ptrTy(), {i64()}, {ci64(16)});
            b->CreateStore(thunk, box);
            b->CreateStore(nullp, b->CreateGEP(i8(), box, ci64(8)));
            return own(TV(box, ft));
        }
        // a closure: its captures move into the box
        FnInstance& inst = getLambdaInstance(v.t, ft.elems);
        if (!(inst.ret == want) && !(want.k == Ty::Void))
            fail("this closure returns `" + inst.ret.str() + "`, expected `" + want.str() + "`");
        std::string key = v.t.str() + "|" + ft.str();
        llvm::Function*& thunk = fnThunks[key];
        llvm::Type* envTy = llType(v.t);
        if (!thunk) {
            llvm::Function* target = inst.fn;
            Ty instRet = inst.ret;
            thunk = freshFn("yen.thunk." + std::to_string(fnThunks.size()), thunkTy, [&](llvm::Function* fn) {
                cur->ret = want;
                std::vector<llvm::Value*> as{b->CreateGEP(i8(), fn->getArg(0), ci64(16))};
                for (size_t i = 0; i < ft.elems.size(); ++i) as.push_back(fn->getArg((unsigned)i + 1));
                llvm::Value* r = b->CreateCall(target, as);
                if (want.k == Ty::Void) {
                    if (instRet.k != Ty::Void && hasRC(instRet)) releaseValue(TV(r, instRet));
                    popScope();
                    b->CreateRetVoid();
                } else {
                    popScope();
                    b->CreateRet(r);
                }
            });
        }
        llvm::Function*& drop = fnDrops[v.t.str()];
        if (!drop && hasRC(v.t)) {
            Ty ct = v.t;
            drop = freshFn("yen.fndrop." + std::to_string(fnDrops.size()),
                           llvm::FunctionType::get(llvm::Type::getVoidTy(*ctx), {ptrTy()}, false),
                           [&](llvm::Function* fn) {
                               releaseValue(TV(b->CreateLoad(envTy, b->CreateGEP(i8(), fn->getArg(0), ci64(16))), ct));
                               popScope();
                               b->CreateRetVoid();
                           });
        }
        uint64_t envSize = mod->getDataLayout().getTypeAllocSize(envTy);
        llvm::Value* box = call("yen_obj_alloc", ptrTy(), {i64()}, {ci64((int64_t)(16 + envSize))});
        b->CreateStore(thunk, box);
        b->CreateStore(drop ? (llvm::Value*)drop : (llvm::Value*)nullp, b->CreateGEP(i8(), box, ci64(8)));
        TV env = take(v);
        b->CreateStore(env.v, b->CreateGEP(i8(), box, ci64(16)));
        return own(TV(box, ft));
    }

    TV callValue(const TV& f, std::vector<TV> args) {
        if (f.t.k == Ty::Func) {
            if (args.size() != f.t.elems.size())
                fail("this function value takes " + std::to_string(f.t.elems.size()) + " argument(s)");
            std::vector<llvm::Type*> lps{ptrTy()};
            std::vector<llvm::Value*> vs{f.v};
            for (size_t i = 0; i < args.size(); ++i) {
                lps.push_back(llType(f.t.elems[i]));
                vs.push_back(implicitConvert(args[i], f.t.elems[i], "argument").v);
            }
            const Ty& ret = *f.t.elem;
            llvm::Value* thunk = b->CreateLoad(ptrTy(), f.v);
            llvm::Value* r = b->CreateCall(llvm::FunctionType::get(llType(ret), lps, false), thunk, vs);
            if (ret.k == Ty::Void) return {nullptr, ret};
            return own(TV(r, ret));
        }
        if (f.t.k == Ty::FnRef) {
            if (args.size() != f.t.fn->parameters.size())
                fail("`" + f.t.fn->name + "` takes " + std::to_string(f.t.fn->parameters.size()) + " argument(s)");
            for (size_t i = 0; i < args.size(); ++i) {
                const std::string& ann = i < f.t.fn->parameterTypes.size() ? f.t.fn->parameterTypes[i] : "";
                if (!ann.empty()) args[i] = implicitConvert(args[i], parseType(ann), "argument");
            }
            return callInstance(f.t.fn, "", nullptr, args);
        }
        if (f.t.k != Ty::Closure) fail("a value of type `" + f.t.str() + "` is not callable");
        std::vector<Ty> argTys;
        for (auto& a : args) argTys.push_back(a.t);
        FnInstance& inst = getLambdaInstance(f.t, argTys);
        auto* env = entryAlloca(llType(f.t), "env");
        b->CreateStore(f.v, env);
        std::vector<llvm::Value*> vs{env};
        for (auto& a : args) vs.push_back(a.v);
        llvm::Value* r = b->CreateCall(inst.fn, vs);
        if (inst.ret.k == Ty::Void) return {nullptr, inst.ret};
        return own(TV(r, inst.ret));
    }

    FnInstance& getLambdaInstance(const Ty& clo, const std::vector<Ty>& argTys) {
        const LambdaExpr* lam = clo.clo->lam;
        if (argTys.size() != lam->parameters.size())
            fail("this lambda takes " + std::to_string(lam->parameters.size()) + " argument(s), got " +
                 std::to_string(argTys.size()));
        std::string key = lambdaKey(clo, argTys);
        auto it = instances.find(key);
        if (it != instances.end()) return it->second;
        Ty ret = inferLambdaReturn(clo, argTys);
        if (!ret.known() && ret.k != Ty::Void) fail("cannot infer the result type of this lambda");

        std::vector<llvm::Type*> lps{ptrTy()};
        for (auto& p : argTys) lps.push_back(llType(p));
        auto* f = llvm::Function::Create(llvm::FunctionType::get(llType(ret), lps, false),
                                         llvm::Function::InternalLinkage, "yen.lambda." + key, mod.get());
        FnInstance& inst = instances[key];
        inst = FnInstance{f, argTys, ret, false};

        auto saved = saveBuilder();
        int savedLine = curLine;
        FnCtx* savedCtx = cur;
        FnCtx fc;
        fc.fn = f;
        fc.ret = ret;
        fc.displayName = "lambda";
        cur = &fc;
        b->SetInsertPoint(llvm::BasicBlock::Create(*ctx, "entry", f));
        beginDebugFunction(fc, "lambda", lam->body ? curLine : curLine);
        pushScope();
        auto argIt = f->arg_begin();
        llvm::Value* env = &*argIt++;
        llvm::Type* envTy = llType(clo);
        for (size_t i = 0; i < clo.clo->names.size(); ++i) {
            const Ty& ct = clo.clo->types[i];
            llvm::Value* v = b->CreateLoad(llType(ct), b->CreateStructGEP(envTy, env, (unsigned)i));
            // Captures are borrowed from the closure, which outlives the call.
            defineLocal(clo.clo->names[i], TV(v, ct), false, /*owning=*/false);
            cur->scopes.back().vars[clo.clo->names[i]].captured = true;
        }
        for (size_t i = 0; i < argTys.size(); ++i, ++argIt) {
            argIt->setName(lam->parameters[i]);
            bool owning = mutatesVar(lam->blockBody.get(), lam->parameters[i]);
            defineLocal(lam->parameters[i], TV(&*argIt, argTys[i]), true, owning);
        }
        if (lam->body) {
            TV v;
            if (ret.k == Ty::Void) emitExpr(lam->body.get());
            else v = take(emitAs(lam->body.get(), ret, "lambda result"));
            emitReturnPath(v);
            cur->scopes.pop_back();
            cur->temps.clear();
        } else {
            emitStmt(lam->blockBody.get());
            if (!terminated()) {
                popScope();
                finishBody("lambda");
            } else {
                cur->scopes.pop_back();
            }
        }
        cur = savedCtx;
        restoreBuilder(saved);
        curLine = savedLine;
        return inst;
    }

    // ======================================================================
    // CLASSES (emission)
    // ======================================================================
    bool inClass(const std::string& cls) { return cur && cur->thisPtr && cur->structName == cls; }

    void checkFieldAccess(ClassInfo& ci, int idx) {
        if (ci.fieldPrivate[idx] && !(cur && cur->structName == ci.fieldOwner[idx]))
            fail("field `" + ci.fields[idx] + "` of class `" + ci.fieldOwner[idx] + "` is private");
    }

    llvm::Value* classFieldPtr(const TV& obj, const std::string& field, Ty& ft) {
        auto& ci = fixedClass(obj.t.name);
        int idx = ci.fieldIndex(field);
        if (idx < 0) fail("class `" + obj.t.name + "` has no field `" + field + "`");
        checkFieldAccess(ci, idx);
        ft = ci.types[idx];
        return b->CreateStructGEP(ci.llty, obj.v, (unsigned)idx + 2);
    }

    // Drop function of a concrete class: releases every reference field.
    llvm::Function* classDropFn(const std::string& name) {
        auto& ci = fixedClass(name);
        if (ci.dropFn) return ci.dropFn;
        auto* f = llvm::Function::Create(llvm::FunctionType::get(llvm::Type::getVoidTy(*ctx), {ptrTy()}, false),
                                         llvm::Function::InternalLinkage, "yen.drop." + name, mod.get());
        ci.dropFn = f;
        auto saved = saveBuilder();
        b->SetInsertPoint(llvm::BasicBlock::Create(*ctx, "entry", f));
        for (size_t i = 0; i < ci.types.size(); ++i)
            if (hasRC(ci.types[i]))
                releaseValue(TV(b->CreateLoad(llType(ci.types[i]), b->CreateStructGEP(ci.llty, f->getArg(0), (unsigned)i + 2)),
                                ci.types[i]));
        b->CreateRetVoid();
        restoreBuilder(saved);
        return f;
    }

    // Name(args): allocate, set defaults, run `init` (inherited if needed).
    TV emitNew(const std::string& name, const CallExpr* c) {
        auto [initOwner, initFn] = findMethod(name, "init");
        std::vector<TV> args;
        if (initFn) {
            args = evalArgs(initFn, c, name);
        } else {
            for (auto& a : c->arguments) args.push_back(emitExpr(a.get()));
        }
        std::vector<Ty> argTys;
        for (auto& a : args) argTys.push_back(a.t);
        fixClass(name, initFn ? &argTys : nullptr);
        auto& ci = fixedClass(name);
        // Every abstract method must have an implementation.
        for (std::string k = name; !k.empty(); k = classes[k].parent)
            for (auto& [mname, fn] : classes[k].methods)
                if (!fn->body && !(findMethod(name, mname).second && findMethod(name, mname).second->body))
                    fail("cannot instantiate class `" + name + "`: abstract method `" + mname + "` is not implemented");
        uint64_t size = mod->getDataLayout().getTypeAllocSize(ci.llty);
        TV obj = own(TV(call("yen_obj_new", ptrTy(), {i64(), i64(), ptrTy()},
                             {ci64((int64_t)size), ci64(ci.id), classDropFn(name)}), Ty::classT(name)));
        // Field defaults, from the root class down.
        std::vector<std::string> chain;
        for (std::string k = name; !k.empty(); k = classes[k].parent) chain.insert(chain.begin(), k);
        for (auto& k : chain) {
            const ClassStmt* cl = classes[k].decl;
            for (size_t i = 0; i < cl->fields.size(); ++i) {
                int idx = ci.fieldIndex(cl->fields[i]);
                const Ty& ft = ci.types[idx];
                llvm::Value* slot = b->CreateStructGEP(ci.llty, obj.v, (unsigned)idx + 2);
                if (i < cl->fieldDefaults.size() && cl->fieldDefaults[i])
                    storeReplacing(slot, emitAs(cl->fieldDefaults[i].get(), ft, "default of `" + cl->fields[i] + "`"));
                else if (ft.k == Ty::Str) b->CreateStore(strConst(""), slot);
                else if (ft.k == Ty::Array) storeReplacing(slot, newArray(*ft.elem, 0));
                else if (ft.k == Ty::Map)
                    storeReplacing(slot, own(TV(call("yen_map_new", ptrTy(), {i64()}, {ci64(sizeOf(*ft.elem))}), ft)));
            }
        }
        if (initFn) {
            callInstance(initFn, initOwner, obj.v, args);
        } else if (!args.empty()) {
            // No init: arguments fill the fields in order (data-class style).
            if (args.size() > ci.fields.size()) fail("class `" + name + "` has " + std::to_string(ci.fields.size()) + " field(s)");
            for (size_t i = 0; i < args.size(); ++i)
                storeReplacing(b->CreateStructGEP(ci.llty, obj.v, (unsigned)i + 2),
                               implicitConvert(args[i], ci.types[i], "field `" + ci.fields[i] + "`"));
        }
        return obj;
    }

    // Calls `method` on an object whose static type is `cls`, dispatching on
    // the dynamic class when subclasses override it.
    TV callClassMethod(const TV& obj, const std::string& method, std::vector<TV> args) {
        const std::string& cls = obj.t.name;
        fixedClass(cls);
        auto base = findMethod(cls, method);
        if (base.second && classes[base.first].privateMethods.count(method) && !(cur && cur->structName == base.first))
            fail("method `" + method + "` of class `" + base.first + "` is private");
        std::vector<std::string> family = classFamily(cls);
        std::vector<std::pair<std::string, const FunctionStmt*>> impls;
        bool same = true;
        for (auto& c : family) {
            auto impl = findMethod(c, method);
            impls.push_back(impl);
            if (impl != impls.front()) same = false;
        }
        if (!base.second && std::all_of(impls.begin(), impls.end(), [](auto& i) { return !i.second; }))
            fail("class `" + cls + "` has no method `" + method + "`");
        if (same && base.second && base.second->body) return callInstance(base.second, base.first, obj.v, args);
        // Dynamic dispatch: a switch on the object's class id.
        std::vector<Ty> argTys;
        for (auto& a : args) argTys.push_back(a.t);
        FnInstance& d = getDispatcher(cls, method, family, impls, argTys);
        std::vector<llvm::Value*> vs{obj.v};
        for (size_t i = 0; i < args.size(); ++i) vs.push_back(implicitConvert(args[i], d.params[i], "argument").v);
        llvm::Value* r = b->CreateCall(d.fn, vs);
        if (d.throws) checkError();
        if (d.ret.k == Ty::Void) return {nullptr, d.ret};
        return own(TV(r, d.ret));
    }

    FnInstance& getDispatcher(const std::string& cls, const std::string& method, const std::vector<std::string>& family,
                              const std::vector<std::pair<std::string, const FunctionStmt*>>& impls,
                              const std::vector<Ty>& argTys) {
        std::string key = "dispatch:" + cls + "." + method + "(";
        for (size_t i = 0; i < argTys.size(); ++i) key += (i ? "," : "") + argTys[i].str();
        key += ")";
        auto it = instances.find(key);
        if (it != instances.end()) return it->second;
        // Return type: the first implementation's (others must agree).
        Ty ret = Ty::unknown();
        std::vector<Ty> params = argTys;
        for (auto& impl : impls) {
            if (!impl.second || !impl.second->body) continue;
            Ty r = inferInstanceReturn(impl.second, impl.first, true, argTys, nullptr);
            ret = ret.k == Ty::Unknown ? r : merge(ret, r);
        }
        if (!ret.known() && ret.k != Ty::Void) fail("cannot infer the return type of `" + cls + "." + method + "`");
        std::vector<llvm::Type*> lps{ptrTy()};
        for (auto& p : params) lps.push_back(llType(p));
        auto* f = llvm::Function::Create(llvm::FunctionType::get(llType(ret), lps, false),
                                         llvm::Function::InternalLinkage, "yen." + key, mod.get());
        FnInstance& inst = instances[key];
        inst = FnInstance{f, params, ret, true};
        for (auto& impl : impls) if (impl.second && throwingFns.count(impl.second)) inst.throws = true;

        auto saved = saveBuilder();
        FnCtx* savedCtx = cur;
        FnCtx fc;
        fc.fn = f;
        fc.ret = ret;
        fc.throws = inst.throws;
        fc.displayName = cls + "." + method;
        cur = &fc;
        auto* entry = llvm::BasicBlock::Create(*ctx, "entry", f);
        auto* bad = llvm::BasicBlock::Create(*ctx, "no_impl", f);
        b->SetInsertPoint(entry);
        llvm::Value* self = f->getArg(0);
        auto* sw = b->CreateSwitch(b->CreateLoad(i64(), self, "classid"), bad);
        for (size_t i = 0; i < family.size(); ++i) {
            auto& impl = impls[i];
            if (!impl.second || !impl.second->body) continue;
            auto* bb = llvm::BasicBlock::Create(*ctx, "case." + family[i], f);
            sw->addCase(llvm::cast<llvm::ConstantInt>(ci64(classes[family[i]].id)), bb);
            b->SetInsertPoint(bb);
            std::vector<TV> as;
            for (size_t a = 0; a < params.size(); ++a) as.push_back(TV(f->getArg((unsigned)a + 1), params[a]));
            TV r = callInstance(impl.second, impl.first, self, as);
            if (ret.k == Ty::Void) b->CreateRetVoid();
            else b->CreateRet(take(implicitConvert(r, ret, "override of `" + method + "`")).v);
            cur->temps.clear();
        }
        b->SetInsertPoint(bad);
        emitPanic(strConst("method `" + method + "` has no implementation for this object (abstract)"));
        cur = savedCtx;
        restoreBuilder(saved);
        return inst;
    }

    // Default text of an object: toString(), data-class form, or a tag.
    TV classToStr(const TV& v) {
        auto ts = findMethod(v.t.name, "toString");
        bool anyOverride = false;
        for (auto& c : classFamily(v.t.name)) anyOverride = anyOverride || classes[c].methods.count("toString");
        if (ts.second || anyOverride) {
            if (!ts.second) fail("class `" + v.t.name + "` needs a toString() when subclasses define one");
            return toStr(callClassMethod(v, "toString", {}));
        }
        auto& ci = fixedClass(v.t.name);
        if (ci.decl->isDataClass) {
            TV str = lit(unqualified(ci.base.empty() ? v.t.name : ci.base) + "(");
            for (size_t i = 0; i < ci.fields.size(); ++i) {
                str = cat(str, lit((i ? ", " : "") + ci.fields[i] + ": "));
                Ty ft;
                llvm::Value* p = classFieldPtr(v, ci.fields[i], ft);
                str = cat(str, toStr(loadShared(p, ft)));
            }
            return cat(str, lit(")"));
        }
        llvm::Value* id = b->CreateLoad(i64(), v.v);
        llvm::Value* nm = b->CreateLoad(ptrTy(), b->CreateGEP(ptrTy(), classNamesTable(), id));
        return cat(cat(lit("{instance of "), TV(nm, Ty::strT())), lit("}"));
    }

    // x is T
    TV emitIs(const IsExpr* is) {
        TV v = emitExpr(is->object.get());
        const std::string& tn = is->typeName;
        if (v.t.k == Ty::Class && classes.count(tn)) {
            if (isSubclass(v.t.name, tn)) return {b->getTrue(), Ty::boolT()};
            if (!isSubclass(tn, v.t.name)) return {b->getFalse(), Ty::boolT()};
            llvm::Value* id = b->CreateLoad(i64(), v.v);
            llvm::Value* acc = b->getFalse();
            for (auto& c : classFamily(tn)) acc = b->CreateOr(acc, b->CreateICmpEQ(id, ci64(classes[c].id)));
            return {acc, Ty::boolT()};
        }
        if (tn == "None" && v.t.k == Ty::Option) return {b->CreateNot(isGood(v)), Ty::boolT()};
        bool match = false;
        static const std::map<std::string, Ty::K> kinds = {
            {"int", Ty::Int}, {"float", Ty::Float}, {"string", Ty::Str}, {"str", Ty::Str}, {"bool", Ty::Bool},
            {"list", Ty::Array}, {"map", Ty::Map}};
        auto k = kinds.find(tn);
        if (k != kinds.end()) match = v.t.k == k->second;
        else if (structs.count(tn) || enums.count(tn) || classes.count(tn)) match = v.t.name == tn;
        return {b->getInt1(match), Ty::boolT()};
    }

    // Shallow copy of an object (fields retained), as its static class.
    TV cloneObject(const TV& o) {
        auto& ci = fixedClass(o.t.name);
        uint64_t size = mod->getDataLayout().getTypeAllocSize(ci.llty);
        TV copy = own(TV(call("yen_obj_new", ptrTy(), {i64(), i64(), ptrTy()},
                              {ci64((int64_t)size), ci64(ci.id), classDropFn(o.t.name)}), o.t));
        for (size_t i = 0; i < ci.fields.size(); ++i) {
            Ty ft = ci.types[i];
            llvm::Value* src = b->CreateStructGEP(ci.llty, o.v, (unsigned)i + 2);
            storeReplacing(b->CreateStructGEP(ci.llty, copy.v, (unsigned)i + 2), loadShared(src, ft));
        }
        return copy;
    }

    // Operator overloading on classes and structs: a + b calls a.__add(b).
    static const char* dunderFor(BinaryOp op) {
        switch (op) {
            case BinaryOp::Add: return "__add";
            case BinaryOp::Sub: return "__sub";
            case BinaryOp::Mul: return "__mul";
            case BinaryOp::Div: return "__div";
            case BinaryOp::Mod: return "__mod";
            case BinaryOp::Equal: case BinaryOp::NotEqual: return "__eq";
            case BinaryOp::Less: return "__lt";
            case BinaryOp::Greater: return "__gt";
            default: return nullptr;
        }
    }

    const FunctionStmt* userOperator(const Ty& t, BinaryOp op, std::string& owner) {
        const char* d = dunderFor(op);
        if (!d) return nullptr;
        if (t.k == Ty::Class) {
            auto m = findMethod(t.name, d);
            owner = m.first;
            return m.second;
        }
        if (t.k == Ty::Struct) {
            auto& si = structInfo(t.name);
            auto it = si.methods.find(d);
            owner = t.name;
            return it == si.methods.end() ? nullptr : it->second;
        }
        return nullptr;
    }

    // ======================================================================
    // CALLS
    // ======================================================================
    // Evaluates call arguments for a user function, honoring named arguments,
    // defaults and parameter annotations.
    // `owner`: the struct whose method is called (its type parameters are
    // visible in the parameter annotations).
    std::vector<TV> evalArgs(const FunctionStmt* fn, const CallExpr* c, const std::string& owner = "") {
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
            if (!ann.empty() && !mentionsTypeParam(ann, fn->typeParams)) {
                Ty pt;
                {
                    auto it = owner.empty() ? structs.end() : structs.find(owner);
                    auto ct = owner.empty() ? classes.end() : classes.find(owner);
                    TypeParamScope sc(typeParamStack, it != structs.end() ? it->second.typeArgs
                                                      : ct != classes.end() ? ct->second.typeArgs
                                                      : (typeParamStack.empty() ? std::map<std::string, Ty>{}
                                                                                : typeParamStack.back()));
                    pt = parseType(ann);
                }
                out.push_back(emitAs(ex, pt, "argument `" + fn->parameters[i] + "`"));
            } else {
                out.push_back(emitExpr(ex));
            }
        }
        return out;
    }

    TV emitCall(const CallExpr* c, const Ty* hint = nullptr) {
        if (auto* v = dynamic_cast<const VariableExpr*>(c->callee.get())) {
            VarRef dummy;
            bool shadowed = lookupVar(v->name, dummy);
            if (shadowed && dummy.t.isCallable()) {
                TV f = loadVar(dummy, v->name);
                std::vector<TV> args;
                for (auto& a : c->arguments) args.push_back(emitExpr(a.get()));
                return callValue(f, args);
            }
            if (!shadowed && !functions.count(v->name) &&
                (v->name == "Some" || v->name == "Ok" || v->name == "Err"))
                return emitWrapCtor(v->name, c, hint);
            if (!shadowed && !functions.count(v->name) && v->name == "chan") return emitChanNew(c, hint);
            if (!shadowed && !functions.count(v->name) && isHttpFn(v->name)) return emitHttp(v->name, c);
            if (!shadowed && !functions.count(v->name) && isSetFn(v->name)) return emitSetFn(v->name, c, hint);
            if (!shadowed && !functions.count(v->name) && (v->name == "json_parse" || v->name == "json_from_string"))
                return emitJsonParse(c, hint);
            if (!shadowed && structs.count(v->name)) {
                std::string sn = v->name;
                if (structs[sn].generic) {
                    std::vector<Ty> argTys;
                    Env env = envFromCurrent();
                    for (auto& a : c->arguments) argTys.push_back(inferExpr(a.get(), env));
                    sn = ctorStruct(v->name, c, argTys, hint, true);
                }
                return emitConstructor(sn, c);
            }
            if (!shadowed && classes.count(v->name)) {
                std::string cn = v->name;
                if (classes[cn].generic) {
                    std::vector<Ty> argTys;
                    Env env = envFromCurrent();
                    for (auto& a : c->arguments) argTys.push_back(inferExpr(a.get(), env));
                    cn = classCtorName(cn, c, argTys, hint, true);
                }
                return emitNew(cn, c);
            }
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
            // Static method: Type.method(...), or enum variant: Enum.Variant(...)
            if (auto* ov = dynamic_cast<const VariableExpr*>(g->object.get())) {
                VarRef dummy;
                if (enums.count(ov->name) && !lookupVar(ov->name, dummy))
                    return emitEnumCtor(ov->name, g->name, c, hint);
                if (classes.count(ov->name) && !lookupVar(ov->name, dummy)) {
                    auto& ci = classes[ov->name];
                    auto sm = ci.statics.find(g->name);
                    if (sm == ci.statics.end()) fail("class `" + ov->name + "` has no static method `" + g->name + "`");
                    std::vector<TV> args = evalArgs(sm->second, c);
                    return callInstance(sm->second, ov->name, nullptr, args, /*isStatic=*/true);
                }
                if (structs.count(ov->name) && !lookupVar(ov->name, dummy)) {
                    auto& si = structs[ov->name];
                    auto m = si.methods.find(g->name);
                    if (m == si.methods.end()) fail("struct `" + ov->name + "` has no method `" + g->name + "`");
                    std::vector<TV> args = evalArgs(m->second, c);
                    return callInstance(m->second, ov->name, nullptr, args, /*isStatic=*/true);
                }
            }
            if (typeOfNow(g->object.get()).k == Ty::Dyn) {
                TV o = emitExpr(g->object.get());
                std::vector<TV> args;
                for (auto& a : c->arguments) args.push_back(emitExpr(a.get()));
                return callDyn(o, g->name, args);
            }
            if (typeOfNow(g->object.get()).k == Ty::Class) {
                TV o = emitExpr(g->object.get());
                auto m = findMethod(o.t.name, g->name);
                if (!m.second && g->name == "clone") return cloneObject(o);
                if (!m.second && fixedClass(o.t.name).fieldIndex(g->name) >= 0) {
                    Ty ft;
                    llvm::Value* p = classFieldPtr(o, g->name, ft);
                    if (ft.isCallable()) {
                        TV fv = loadShared(p, ft);
                        std::vector<TV> args;
                        for (auto& a : c->arguments) args.push_back(emitExpr(a.get()));
                        return callValue(fv, args);
                    }
                }
                bool anyImpl = m.second != nullptr;
                for (auto& sub : classFamily(o.t.name)) anyImpl = anyImpl || findMethod(sub, g->name).second;
                if (!anyImpl) fail("class `" + o.t.name + "` has no method `" + g->name + "`");
                const FunctionStmt* sig = m.second;
                if (!sig) for (auto& sub : classFamily(o.t.name)) if (!sig) sig = findMethod(sub, g->name).second;
                // Annotations are read in the defining class (it has the type arguments).
                std::vector<TV> args = evalArgs(sig, c, m.second ? m.first : o.t.name);
                return callClassMethod(o, g->name, args);
            }
            LV obj = emitLValue(g->object.get());
            if (obj.t.k == Ty::Enum && enums.count(obj.t.name) && enums[obj.t.name].methods.count(g->name)) {
                const FunctionStmt* m = enums[obj.t.name].methods[g->name];
                std::vector<TV> args = evalArgs(m, c, obj.t.name);
                return callInstance(m, obj.t.name, obj.ptr, args);
            }
            if (obj.t.k == Ty::Struct) {
                auto& si = structInfo(obj.t.name);
                auto m = si.methods.find(g->name);
                int fidx = si.fieldIndex(g->name);
                if (m == si.methods.end() && fidx >= 0 && si.types[fidx].isCallable()) {
                    // a field holding a function: obj.on_click(x)
                    TV fv = loadShared(b->CreateStructGEP(si.llty, obj.ptr, (unsigned)fidx), si.types[fidx]);
                    std::vector<TV> args;
                    for (auto& a : c->arguments) args.push_back(emitExpr(a.get()));
                    return callValue(fv, args);
                }
                if (m == si.methods.end()) fail("struct `" + obj.t.name + "` has no method `" + g->name + "`");
                // A borrowed receiver (parameter, capture, binding) gets a private
                // copy: methods may replace its fields.
                llvm::Value* self = obj.ptr;
                if (!obj.owningRoot && hasRC(obj.t))
                    self = pinToSlot(TV(b->CreateLoad(llType(obj.t), obj.ptr), obj.t));
                std::vector<TV> args = evalArgs(m->second, c, obj.t.name);
                // `this` points into an array or map: borrow it for the call, so
                // growing or freeing it meanwhile panics instead of dangling.
                if (obj.container && self == obj.ptr) {
                    call("yen_borrow", llvm::Type::getVoidTy(*ctx), {ptrTy(), i64()}, {obj.container, lineConst()});
                    unborrowAfterCall = obj.container;
                }
                return callInstance(m->second, obj.t.name, self, args);
            }
            bool localVar = false;
            if (auto* ov = dynamic_cast<const VariableExpr*>(g->object.get())) {
                VarRef r;
                localVar = lookupVar(ov->name, r) && !r.global;
            }
            TV o = localVar ? TV(b->CreateLoad(llType(obj.t), obj.ptr), obj.t) : loadShared(obj.ptr, obj.t);
            std::vector<TV> args;
            for (size_t ai = 0; ai < c->arguments.size(); ++ai) {
                const Ty* h = nullptr;
                if (o.t.k == Ty::Array) h = o.t.elem.get();
                // m.get_or(k, default) / m.set(k, v): the value has the map's value type
                if (o.t.k == Ty::Map && ai == 1 && (g->name == "get_or" || g->name == "set")) h = o.t.elem.get();
                args.push_back(emitExpr(c->arguments[ai].get(), h));
            }
            return builtinMethod(o, g->name, args, c);
        }
        if (auto* sup = dynamic_cast<const SuperExpr*>(c->callee.get())) {
            if (!cur || !cur->thisPtr || !classes.count(cur->structName))
                fail("`super` can only be used inside a class method");
            const std::string& parent = classes[cur->structName].parent;
            if (parent.empty()) fail("class `" + cur->structName + "` has no parent class");
            auto m = findMethod(parent, sup->methodName);
            if (!m.second || !m.second->body)
                fail("parent class `" + parent + "` has no method `" + sup->methodName + "`");
            std::vector<TV> args = evalArgs(m.second, c);
            if (sup->methodName == "init") {
                std::vector<Ty> tys;
                for (auto& a : args) tys.push_back(a.t);
                fixClass(parent, &tys);
            }
            return callInstance(m.second, m.first, cur->thisPtr, args);  // static (non-virtual) call
        }
        TV f = emitExpr(c->callee.get());
        if (!f.t.isCallable()) fail("a value of type `" + f.t.str() + "` is not callable");
        std::vector<TV> args;
        for (auto& a : c->arguments) args.push_back(emitExpr(a.get()));
        return callValue(f, args);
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
                else if (pt.k == Ty::Ptr && args[i].t.k == Ty::Struct) {
                    if (hasRC(args[i].t))
                        fail("struct `" + args[i].t.str() + "` passed to C must have only number and bool fields");
                    auto* tmp = entryAlloca(llType(args[i].t), "cstruct");
                    b->CreateStore(args[i].v, tmp);
                    vs.push_back(tmp);
                } else if (pt.k == Ty::Ptr && args[i].t.k == Ty::Str) {
                    vs.push_back(args[i].v);  // a string's characters, read-only
                } else {
                    vs.push_back(implicitConvert(args[i], pt, "argument of `" + name + "`").v);
                }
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
        if (ef.ret.k == Ty::Void) return {nullptr, ef.ret};
        // C strings are copied into reference-counted YEN strings.
        if (ef.ret.k == Ty::Str) return rtStr("yen_str_from_c", {ptrTy()}, {r});
        return {r, ef.ret};
    }

    TV emitConstructor(const std::string& sname, const CallExpr* c) {
        auto& si = structInfo(sname);
        Ty st = Ty::structT(sname);
        auto init = si.methods.find("init");
        if (init != si.methods.end()) {
            auto* tmp = entryAlloca(si.llty, "new." + sname);
            b->CreateStore(llvm::Constant::getNullValue(si.llty), tmp);
            std::vector<TV> args = evalArgs(init->second, c, sname);
            callInstance(init->second, sname, tmp, args);
            return own(TV(b->CreateLoad(si.llty, tmp), st));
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
            TV v = take(emitAs(slots[i], si.types[i], "field `" + si.fields[i] + "`"));
            agg = b->CreateInsertValue(agg, v.v, {(unsigned)i});
        }
        return own(TV(agg, st));
    }

    TV callInstance(const FunctionStmt* fn, const std::string& structName, llvm::Value* thisPtr,
                    std::vector<TV> args, bool isStatic = false) {
        llvm::Value* unborrow = unborrowAfterCall;  // taken before any nested codegen
        unborrowAfterCall = nullptr;
        std::vector<Ty> argTys;
        for (auto& a : args) argTys.push_back(a.t);
        bool hasThis = !structName.empty() && !isStatic;
        FnInstance& inst = getInstance(fn, structName, hasThis, argTys);
        std::vector<llvm::Value*> vs;
        if (hasThis) vs.push_back(thisPtr);
        for (size_t i = 0; i < args.size(); ++i)
            vs.push_back(implicitConvert(args[i], inst.params[i], "argument `" + fn->parameters[i] + "`").v);
        llvm::Value* r = b->CreateCall(inst.fn, vs);
        // released before an error propagates, so the borrow never outlives the call
        if (unborrow) call("yen_unborrow", llvm::Type::getVoidTy(*ctx), {ptrTy()}, {unborrow});
        if (inst.throws) checkError();
        if (inst.ret.k == Ty::Void) return {nullptr, inst.ret};
        return own(TV(r, inst.ret));  // results are returned +1
    }
    llvm::Value* unborrowAfterCall = nullptr;

    FnInstance& getInstance(const FunctionStmt* fn, const std::string& structName, bool hasThis,
                            const std::vector<Ty>& argTys) {
        auto targs = typeArgsFor(fn, structName, argTys);
        if (!typeParamsBound(fn, targs)) {
            std::string got;
            for (auto& a : argTys) got += (got.empty() ? "" : ", ") + a.str();
            fail("cannot infer the type parameters of `" + fn->name + "` from arguments (" + got + ")");
        }
        if (!fn->typeBounds.empty()) checkBounds(fn->typeBounds, targs, "`" + fn->name + "`");
        TypeParamScope tpScope(typeParamStack, targs);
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
        if (isExported) {
            for (auto& p : params)
                if (hasRC(p)) fail("exported function `" + fn->name + "` can only take numbers and bools (C ABI)");
            if (hasRC(ret)) fail("exported function `" + fn->name + "` can only return numbers and bools (C ABI)");
        }
        std::string sym = isExported ? fn->name : "yen." + key;
        auto* f = llvm::Function::Create(ft, isExported ? llvm::Function::ExternalLinkage
                                                        : llvm::Function::InternalLinkage, sym, mod.get());
        FnInstance& inst = instances[key];
        inst = FnInstance{f, params, ret, hasThis};
        inst.throws = throwingFns.count(fn) && !isExported;  // errors cannot cross the C ABI: they panic
        {
            std::string sig = "func " + fn->name + "(";
            for (size_t i = 0; i < params.size(); ++i)
                sig += (i ? ", " : "") + fn->parameters[i] + ": " + params[i].str();
            sig += ")";
            if (ret.k != Ty::Void) sig += " -> " + ret.str();
            int saved = curLine;
            curLine = fn->location.line;
            typeNotes.push_back({curLine, fn->name, sig});
            for (size_t i = 0; i < params.size(); ++i) typeNotes.push_back({curLine, fn->parameters[i], params[i].str()});
            curLine = saved;
        }

        // Emit the body in a fresh context.
        auto saved = saveBuilder();
        FnCtx* savedCtx = cur;
        FnCtx fc;
        fc.fn = f;
        fc.ret = ret;
        fc.throws = inst.throws;
        fc.structName = structName;
        fc.displayName = structName.empty() ? fn->name : structName + "." + fn->name;
        cur = &fc;
        auto* entry = llvm::BasicBlock::Create(*ctx, "entry", f);
        b->SetInsertPoint(entry);
        beginDebugFunction(fc, fc.displayName, fn->location.line);
        pushScope();
        auto argIt = f->arg_begin();
        if (hasThis) {
            argIt->setName("this");
            fc.thisPtr = &*argIt;
            ++argIt;
        }
        for (size_t i = 0; i < params.size(); ++i, ++argIt) {
            argIt->setName(fn->parameters[i]);
            // Arguments are borrowed from the caller; a parameter the body
            // reassigns or modifies takes its own reference.
            bool owning = mutatesVar(fn->body.get(), fn->parameters[i]);
            defineLocal(fn->parameters[i], TV(&*argIt, params[i]), true, owning);
        }
        emitStmt(fn->body.get());
        if (!terminated()) {
            popScope();
            finishBody(fn->name);
        } else {
            cur->scopes.pop_back();
        }
        cur = savedCtx;
        restoreBuilder(saved);
        curLine = savedLine;
        return inst;
    }

    void finishBody(const std::string& fname) {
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
        emitPanic(strConst("function `" + fname + "` reached its end without returning a value"));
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
        if (emitStdFn(name, a, out)) return true;
        static const std::map<std::string, int> dtParts = {{"datetime_year", 0}, {"datetime_month", 1},
            {"datetime_day", 2}, {"datetime_hour", 3}, {"datetime_minute", 4}, {"datetime_second", 5}, {"datetime_weekday", 6}};
        if (auto dp = dtParts.find(name); dp != dtParts.end()) {
            if (a.size() != 1 || !a[0].t.isNum()) fail("`" + name + "` takes a timestamp");
            out = {call("yen_datetime_part", i64(), {f64(), i64()}, {numCast(a[0], Ty::floatT()).v, ci64(dp->second)}),
                   Ty::intT()};
            return true;
        }
        if (name == "socket_recv_from") {  // (data, "address:port")
            if (a.empty() || a.size() > 2 || !a[0].t.isInt()) fail("`socket_recv_from` takes a socket and an optional size");
            auto* peer = entryAlloca(ptrTy(), "peer");
            llvm::Value* mx = a.size() == 2 ? intCast(a[1].v, a[1].t, Ty::intT()) : (llvm::Value*)ci64(65536);
            markErrorLine();
            llvm::Value* data = call("yen_socket_recv_from", ptrTy(), {i64(), i64(), ptrTy()},
                                     {intCast(a[0].v, a[0].t, Ty::intT()), mx, peer});
            checkError();
            Ty tt = Ty::tupleT({Ty::strT(), Ty::strT()});
            llvm::Value* agg = llvm::UndefValue::get(llType(tt));
            agg = b->CreateInsertValue(b->CreateInsertValue(agg, data, {0}), b->CreateLoad(ptrTy(), peer), {1});
            out = own(TV(agg, tt));
            return true;
        }
        // testing helpers (import 'testing')
        if (name == "test_describe" || name == "test_it") {
            if (a.size() != 1 || a[0].t.k != Ty::Str) fail("`" + name + "` takes a name");
            call(name == "test_describe" ? "yen_test_describe" : "yen_test_it", llvm::Type::getVoidTy(*ctx), {ptrTy()}, {a[0].v});
            out = {nullptr, Ty::voidT()};
            return true;
        }
        if (name == "test_reset") {
            call("yen_test_reset", llvm::Type::getVoidTy(*ctx), {}, {});
            out = {nullptr, Ty::voidT()};
            return true;
        }
        if (name == "test_summary") {
            out = own(TV(call("yen_test_summary", ptrTy(), {}, {}), Ty::mapT(Ty::intT())));
            return true;
        }
        if (name == "test_assert_eq" || name == "test_assert_neq" || name == "test_assert_true" || name == "test_assert_false") {
            bool two = name == "test_assert_eq" || name == "test_assert_neq";
            if (a.size() != (two ? 2u : 1u)) fail("`" + name + "` takes " + std::string(two ? "two values" : "one value"));
            llvm::Value* ok;
            const char *failText, *error;
            if (two) {
                ok = emitEq(a[0], a[1], nullptr, nullptr);
                if (name == "test_assert_neq") ok = b->CreateNot(ok);
                failText = name == "test_assert_eq" ? "expected values to be equal" : "expected values to be not equal";
                error = name == "test_assert_eq" ? "assert_eq failed: values are not equal" : "assert_neq failed: values are equal";
            } else {
                ok = toBool(a[0], "argument of `" + name + "`");
                if (name == "test_assert_false") ok = b->CreateNot(ok);
                failText = name == "test_assert_true" ? "expected truthy value" : "expected falsy value";
                error = name == "test_assert_true" ? "assert_true failed: value is falsy" : "assert_false failed: value is truthy";
            }
            markErrorLine();
            call("yen_test_check", llvm::Type::getVoidTy(*ctx), {i8(), ptrTy(), ptrTy()}, {toI8(ok), strConst(failText), strConst(error)});
            checkError();
            out = {b->getTrue(), Ty::boolT()};
            return true;
        }
        static const std::map<std::string, const char*> colors = {
            {"color_red", "31"}, {"color_green", "32"}, {"color_yellow", "33"}, {"color_blue", "34"},
            {"color_magenta", "35"}, {"color_cyan", "36"}, {"color_bold", "1"}, {"color_dim", "2"},
            {"color_underline", "4"}, {"color_bg_red", "41"}, {"color_bg_green", "42"}, {"color_bg_blue", "44"}};
        if (auto col = colors.find(name); col != colors.end()) {
            if (a.size() != 1 || a[0].t.k != Ty::Str) fail("`" + name + "` takes a string");
            out = own(TV(call("yen_color", ptrTy(), {ptrTy(), ptrTy()}, {strConst(col->second), a[0].v}), Ty::strT()));
            return true;
        }
        if (name == "color_reset") {
            if (!a.empty()) fail("`color_reset` takes no arguments");
            out = lit("\033[0m");
            return true;
        }
        if (name == "csv_parse_header") {  // [{column: value}] using the first row as names
            if (a.size() != 1 || a[0].t.k != Ty::Str) fail("`csv_parse_header` takes the CSV text");
            Ty table = Ty::arrayT(Ty::arrayT(Ty::strT()));
            Ty rowMap = Ty::mapT(Ty::strT());
            TV rows = own(TV(call("yen_csv_parse", ptrTy(), {ptrTy()}, {a[0].v}), table));
            TV res = newArray(rowMap, 0);
            auto* hdrSlot = entryAlloca(ptrTy(), "csv.header");
            b->CreateStore(llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(*ctx)), hdrSlot);
            forEachElement(rows, [&](llvm::Value* idx, const TV& row) {
                auto* firstBB = newBB("csv.first");
                auto* restBB = newBB("csv.row");
                auto* nextBB = newBB("csv.next");
                b->CreateCondBr(b->CreateICmpEQ(idx, ci64(0)), firstBB, restBB);
                b->SetInsertPoint(firstBB);
                b->CreateStore(row.v, hdrSlot);  // borrowed: `rows` keeps it alive
                b->CreateBr(nextBB);
                b->SetInsertPoint(restBB);
                {
                    size_t mark = cur->temps.size();
                    TV header(b->CreateLoad(ptrTy(), hdrSlot), Ty::arrayT(Ty::strT()));
                    TV m = own(TV(call("yen_map_new", ptrTy(), {i64()}, {ci64(8)}), rowMap));
                    forEachElement(header, [&](llvm::Value* col, const TV& colName) {
                        auto* hasBB = newBB("csv.cell");
                        auto* skipBB = newBB("csv.skip");
                        b->CreateCondBr(b->CreateICmpSLT(col, arrLen(row.v)), hasBB, skipBB);
                        b->SetInsertPoint(hasBB);
                        TV cell(b->CreateLoad(ptrTy(), b->CreateInBoundsGEP(ptrTy(), arrData(row.v), col)), Ty::strT());
                        storeReplacing(mapPutSlot(m, colName.v), cell);
                        b->CreateBr(skipBB);
                        b->SetInsertPoint(skipBB);
                    });
                    arrPush(res, m);
                    flushTemps(mark);
                }
                b->CreateBr(nextBB);
                b->SetInsertPoint(nextBB);
            });
            out = res;
            return true;
        }
        if (name == "socket_accept") {  // (client fd, "address:port"), like the interpreter's [fd, addr]
            if (a.size() != 1 || !a[0].t.isInt()) fail("`socket_accept` takes a listening socket");
            auto* addrSlot = entryAlloca(ptrTy(), "peer");
            markErrorLine();
            llvm::Value* fd = call("yen_socket_accept", i64(), {i64(), ptrTy()}, {intCast(a[0].v, a[0].t, Ty::intT()), addrSlot});
            checkError();
            Ty tt = Ty::tupleT({Ty::intT(), Ty::strT()});
            llvm::Value* agg = llvm::UndefValue::get(llType(tt));
            agg = b->CreateInsertValue(b->CreateInsertValue(agg, fd, {0}), b->CreateLoad(ptrTy(), addrSlot), {1});
            out = own(TV(agg, tt));
            return true;
        }
        if (name == "json_to_string" || name == "json_stringify") {
            if (a.size() != 1) fail("`" + name + "` takes one value");
            out = jsonEncode(a[0]);
            return true;
        }
        if (!a.empty() && a[0].t.k == Ty::Chan) {
            std::vector<TV> rest(a.begin() + 1, a.end());
            if (chanBuiltin(name, a[0], rest, out)) return true;
        }
        if (name == "atomic") {
            if (a.size() > 1 || (a.size() == 1 && !a[0].t.isInt())) fail("`atomic` takes an optional integer");
            llvm::Value* v0 = a.empty() ? (llvm::Value*)ci64(0) : intCast(a[0].v, a[0].t, Ty::intT());
            out = own(TV(call("yen_atomic_new", ptrTy(), {i64()}, {v0}), Ty::atomicT()));
            return true;
        }
        if (name == "mutex") {
            if (!a.empty()) fail("`mutex` takes no arguments");
            out = own(TV(call("yen_mutex_new", ptrTy(), {}, {}), Ty::mutexT()));
            return true;
        }
        if (name == "wait_all") {
            if (!a.empty()) fail("`wait_all` takes no arguments");
            call("yen_wait_all", llvm::Type::getVoidTy(*ctx), {}, {});
            out = {nullptr, Ty::voidT()};
            return true;
        }
        auto form = methodForms().find(name);
        if (form != methodForms().end() && !a.empty() && (a[0].t.k == Ty::Array || a[0].t.k == Ty::Map)) {
            out = builtinMethod(a[0], form->second, std::vector<TV>(a.begin() + 1, a.end()), nullptr);
            return true;
        }
        auto need = [&](size_t n) {
            if (a.size() != n) fail("`" + rawName + "` takes " + std::to_string(n) + " argument(s), got " +
                                    std::to_string(a.size()));
        };
        auto needStr = [&](size_t i) {
            if (a[i].t.k != Ty::Str) fail("argument " + std::to_string(i + 1) + " of `" + rawName +
                                          "` must be a string, found `" + a[i].t.str() + "`");
        };
        // Raw memory for C interop: mem_alloc(n) -> ptr, mem_get_T(p, off),
        // mem_set_T(p, off, v), mem_free(p), null_ptr(), is_null(p).
        if (name == "null_ptr") {
            need(0);
            out = {llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(*ctx)), Ty::ptrT()};
            return true;
        }
        if (name == "is_null") {
            need(1);
            if (a[0].t.k != Ty::Ptr) fail("`is_null` needs a ptr");
            out = {b->CreateICmpEQ(a[0].v, llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(*ctx))), Ty::boolT()};
            return true;
        }
        if (name == "mem_alloc") {
            need(1);
            if (!a[0].t.isInt()) fail("`mem_alloc` needs a byte count");
            out = {call("calloc", ptrTy(), {i64(), i64()}, {intCast(a[0].v, a[0].t, Ty::intT()), ci64(1)}), Ty::ptrT()};
            return true;
        }
        if (name == "mem_free") {
            need(1);
            if (a[0].t.k != Ty::Ptr) fail("`mem_free` needs a ptr");
            call("free", llvm::Type::getVoidTy(*ctx), {ptrTy()}, {a[0].v});
            out = {nullptr, Ty::voidT()};
            return true;
        }
        if (name.rfind("mem_get_", 0) == 0 || name.rfind("mem_set_", 0) == 0) {
            bool set = name[4] == 's';
            Ty t = memType(name.substr(8));
            need(set ? 3 : 2);
            if (a[0].t.k != Ty::Ptr) fail("`" + name + "` needs a ptr as its first argument");
            if (!a[1].t.isInt()) fail("`" + name + "` needs an integer byte offset");
            llvm::Value* p = b->CreateGEP(i8(), a[0].v, intCast(a[1].v, a[1].t, Ty::intT()));
            if (set) {
                TV v = t.isNum() ? numCast(a[2], t) : implicitConvert(a[2], t, "memory value");
                b->CreateStore(v.v, p);
                out = {nullptr, Ty::voidT()};
            } else {
                out = {b->CreateLoad(llType(t), p), t};
            }
            return true;
        }
        if (name == "os_args" || name == "args") {
            need(0);
            out = own(TV(call("yen_args", ptrTy(), {}, {}), Ty::arrayT(Ty::strT())));
            return true;
        }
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
            if (a[0].t.k == Ty::Map) { out = {call("yen_map_len", i64(), {ptrTy()}, {a[0].v}), Ty::intT()}; return true; }
            if (a[0].t.k == Ty::Str) { out = {call("yen_str_len", i64(), {ptrTy()}, {a[0].v}), Ty::intT()}; return true; }
            fail("`len` needs an array or a string, found `" + a[0].t.str() + "`");
        }
        if (name == "str") { need(1); out = toStr(a[0]); return true; }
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
            panicWith([&] {
                TV msg = cat(lit("assertion failed: left" + op + "right (left: "), toStr(a[0]));
                return cat(cat(msg, lit(", right: ")), cat(toStr(a[1]), lit(")")));
            });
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
            panicWith([&] { return toStr(a[0]); });
            startDeadBlock();
            out = {nullptr, Ty::voidT()};
            return true;
        }
        if (name == "input") {
            TV prompt = a.empty() ? lit("") : toStr(a[0]);
            out = rtStr("yen_read_line", {ptrTy()}, {prompt.v});
            return true;
        }
        if (name == "io_read_file") {
            need(1); needStr(0);
            out = rtStr("yen_read_file", {ptrTy()}, {a[0].v});
            return true;
        }
        if (name == "io_write_file" || name == "io_append_file") {
            need(2); needStr(0);
            llvm::Value* app = llvm::ConstantInt::get(i8(), name == "io_append_file");
            out = {fromI8(call("yen_write_file", i8(), {ptrTy(), ptrTy(), i8()}, {a[0].v, toStr(a[1]).v, app})),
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
        auto needM = [&](size_t n) {
            if (args.size() != n) fail("`." + m + "()` takes " + std::to_string(n) + " argument(s)");
        };
        if (o.t.k == Ty::Atomic) {
            auto intArg = [&](size_t i) {
                if (i >= args.size() || !args[i].t.isInt()) fail("`." + m + "()` needs an integer argument");
                return intCast(args[i].v, args[i].t, Ty::intT());
            };
            if (m == "get") { needM(0); return {call("yen_atomic_get", i64(), {ptrTy()}, {o.v}), Ty::intT()}; }
            if (m == "add" || m == "sub") {
                needM(1);
                llvm::Value* d = m == "add" ? intArg(0) : b->CreateNeg(intArg(0));
                return {call("yen_atomic_add", i64(), {ptrTy(), i64()}, {o.v, d}), Ty::intT()};
            }
            if (m == "inc" || m == "dec") {
                needM(0);
                return {call("yen_atomic_add", i64(), {ptrTy(), i64()}, {o.v, ci64(m == "inc" ? 1 : -1)}), Ty::intT()};
            }
            if (m == "set") {
                needM(1);
                call("yen_atomic_set", llvm::Type::getVoidTy(*ctx), {ptrTy(), i64()}, {o.v, intArg(0)});
                return {nullptr, Ty::voidT()};
            }
            if (m == "cas" || m == "compare_and_swap") {
                needM(2);
                return {fromI8(call("yen_atomic_cas", i8(), {ptrTy(), i64(), i64()}, {o.v, intArg(0), intArg(1)})),
                        Ty::boolT()};
            }
            fail("atomics have no method `" + m + "` (use get, set, add, sub, inc, dec, cas)");
        }
        if (o.t.k == Ty::Mutex) {
            needM(0);
            if (m == "lock" || m == "unlock") {
                call(m == "lock" ? "yen_mutex_lock" : "yen_mutex_unlock", llvm::Type::getVoidTy(*ctx), {ptrTy()}, {o.v});
                return {nullptr, Ty::voidT()};
            }
            if (m == "try_lock") return {fromI8(call("yen_mutex_try_lock", i8(), {ptrTy()}, {o.v})), Ty::boolT()};
            fail("mutexes have no method `" + m + "` (use lock, unlock, try_lock)");
        }
        if (o.t.k == Ty::Set) {
            auto needS = [&](size_t n) { if (args.size() != n) fail("`." + m + "()` takes " + std::to_string(n) + " argument(s)"); };
            if (m == "add") { needS(1); setInsert(o, args[0]); return {nullptr, Ty::voidT()}; }
            if (m == "has" || m == "contains") { needS(1); return {setHas(o, args[0]), Ty::boolT()}; }
            if (m == "remove") { needS(1); return {setRemove(o, args[0]), Ty::boolT()}; }
            if (m == "len" || m == "size") { needS(0); return {call("yen_map_len", i64(), {ptrTy()}, {o.v}), Ty::intT()}; }
            if (m == "is_empty") { needS(0); return {b->CreateICmpEQ(call("yen_map_len", i64(), {ptrTy()}, {o.v}), ci64(0)), Ty::boolT()}; }
            if (m == "to_list" || m == "values") { needS(0); return setElements(o); }
            if (m == "union" || m == "intersect" || m == "difference") { needS(1); return setCombine(m, o, args[0]); }
            fail("sets have no method `" + m + "` (add, has, remove, len, is_empty, to_list, union, intersect, difference)");
        }
        if (o.t.k == Ty::Chan) {
            TV out;
            if (chanBuiltin(m, o, args, out)) return out;
            fail("channels have no method `" + m + "` (use send, recv, try_recv, close, len)");
        }
        auto need = [&](size_t n) {
            if (args.size() != n) fail("`." + m + "()` takes " + std::to_string(n) + " argument(s)");
        };
        if (o.t.k == Ty::Option || o.t.k == Ty::Result) {
            bool isOpt = o.t.k == Ty::Option;
            if (m == "is_some" || m == "is_ok") { need(0); return {isGood(o), Ty::boolT()}; }
            if (m == "is_none" || m == "is_err") { need(0); return {b->CreateNot(isGood(o)), Ty::boolT()}; }
            if (m == "unwrap" || m == "expect") {
                need(m == "expect" ? 1 : 0);
                auto* badBB = newBB("unwrap.fail");
                auto* okBB = newBB("unwrap.ok");
                b->CreateCondBr(isGood(o), okBB, badBB, llvm::MDBuilder(*ctx).createBranchWeights(1 << 20, 1));
                b->SetInsertPoint(badBB);
                panicWith([&] {
                    if (m == "expect") return toStr(args[0]);
                    if (isOpt) return lit("called `unwrap()` on a `None` value");
                    return cat(lit("called `unwrap()` on an `Err` value: "), toStr(errPayload(o)));
                });
                b->SetInsertPoint(okBB);
                return payload(o);
            }
            if (m == "unwrap_or") {
                need(1);
                TV d = implicitConvert(args[0], *o.t.elem, "unwrap_or default");
                return {b->CreateSelect(isGood(o), payload(o).v, d.v), *o.t.elem};
            }
            if (m == "unwrap_err" && !isOpt) {
                need(0);
                panicIf(isGood(o), "called `unwrap_err()` on an `Ok` value");
                return errPayload(o);
            }
            fail("no method `" + m + "` on `" + o.t.str() + "`");
        }
        if (o.t.k == Ty::Map) {
            const Ty& vt = *o.t.elem;
            auto key = [&](size_t i) -> llvm::Value* {
                if (args.size() <= i || args[i].t.k != Ty::Str) fail("`." + m + "()` needs a string key");
                return args[i].v;
            };
            auto nullp = llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(*ctx));
            if (m == "len" || m == "length" || m == "size") {
                need(0);
                return {call("yen_map_len", i64(), {ptrTy()}, {o.v}), Ty::intT()};
            }
            if (m == "is_empty") {
                need(0);
                return {b->CreateICmpEQ(call("yen_map_len", i64(), {ptrTy()}, {o.v}), ci64(0)), Ty::boolT()};
            }
            if (m == "has" || m == "contains_key" || m == "contains") {
                need(1);
                return {b->CreateICmpNE(call("yen_map_get", ptrTy(), {ptrTy(), ptrTy()}, {o.v, key(0)}), nullp), Ty::boolT()};
            }
            if (m == "keys") { need(0); return own(TV(call("yen_map_keys", ptrTy(), {ptrTy()}, {o.v}), Ty::arrayT(Ty::strT()))); }
            if (m == "values") {
                need(0);
                return own(TV(call("yen_map_values", ptrTy(), {ptrTy(), ptrTy()}, {o.v, retainSlotOrNull(vt)}),
                              Ty::arrayT(vt)));
            }
            if (m == "remove") {
                need(1);
                call("yen_check_map_unborrowed", llvm::Type::getVoidTy(*ctx), {ptrTy()}, {o.v});
                if (hasRC(vt)) {
                    // Drop the removed value.
                    llvm::Value* p = call("yen_map_get", ptrTy(), {ptrTy(), ptrTy()}, {o.v, key(0)});
                    auto* hitBB = newBB("remove.hit");
                    auto* contBB = newBB("remove.cont");
                    b->CreateCondBr(b->CreateICmpNE(p, nullp), hitBB, contBB);
                    b->SetInsertPoint(hitBB);
                    releaseValue(TV(b->CreateLoad(llType(vt), p), vt));
                    b->CreateStore(llvm::Constant::getNullValue(llType(vt)), p);
                    b->CreateBr(contBB);
                    b->SetInsertPoint(contBB);
                }
                return {fromI8(call("yen_map_remove", i8(), {ptrTy(), ptrTy()}, {o.v, key(0)})), Ty::boolT()};
            }
            if (m == "set") {
                need(2);
                TV v = implicitConvert(args[1], vt, "map value");
                storeReplacing(mapPutSlot(o, key(0)), v);
                return {nullptr, Ty::voidT()};
            }
            if (m == "get" || m == "get_or") {
                need(m == "get" ? 1 : 2);
                llvm::Value* p = call("yen_map_get", ptrTy(), {ptrTy(), ptrTy()}, {o.v, key(0)});
                Ty rt = m == "get" ? Ty::optionT(vt) : vt;
                auto* hitBB = newBB("mapget.hit");
                auto* missBB = newBB("mapget.miss");
                auto* endBB = newBB("mapget.end");
                b->CreateCondBr(b->CreateICmpNE(p, nullp), hitBB, missBB);
                // Both branches produce +1 (the result outlives the map slot).
                b->SetInsertPoint(hitBB);
                size_t mark = cur->temps.size();
                TV hit(b->CreateLoad(llType(vt), p), vt);
                hit = m == "get" ? take(someOf(rt, hit)) : take(hit);
                flushTemps(mark);
                auto* hitEnd = b->GetInsertBlock();
                b->CreateBr(endBB);
                b->SetInsertPoint(missBB);
                TV miss;
                if (m == "get") {
                    miss = noneOf(rt);
                } else {
                    TV d = implicitConvert(args[1], vt, "default");
                    d.owned = false;  // the argument stays a statement temporary; retain a copy
                    miss = take(d);
                }
                auto* missEnd = b->GetInsertBlock();
                b->CreateBr(endBB);
                b->SetInsertPoint(endBB);
                auto* phi = b->CreatePHI(llType(rt), 2);
                phi->addIncoming(hit.v, hitEnd);
                phi->addIncoming(miss.v, missEnd);
                return own(TV(phi, rt));
            }
            fail("no method `" + m + "` on `" + o.t.str() + "`");
        }
        if (o.t.k == Ty::Array) {
            const Ty& et = *o.t.elem;
            auto fnArg = [&](size_t i) -> const TV& {
                if (args.size() <= i || !args[i].t.isCallable())
                    fail("`." + m + "()` needs a function or lambda argument");
                return args[i];
            };
            auto ifThen = [&](llvm::Value* cond, const std::function<void()>& body) {
                auto* thenBB = newBB("hof.then");
                auto* contBB = newBB("hof.cont");
                b->CreateCondBr(cond, thenBB, contBB);
                b->SetInsertPoint(thenBB);
                body();
                b->CreateBr(contBB);
                b->SetInsertPoint(contBB);
            };
            if (m == "map") {
                need(1);
                const TV& f = fnArg(0);
                Ty rt = callResultType(f.t, {et});
                if (!rt.known()) fail("cannot infer the result type of the function passed to `map`");
                TV res = newArray(rt, 0);
                forEachElement(o, [&](llvm::Value*, const TV& el) { arrPush(res, callValue(f, {el})); });
                return res;
            }
            if (m == "filter") {
                need(1);
                const TV& f = fnArg(0);
                TV res = newArray(et, 0);
                forEachElement(o, [&](llvm::Value*, const TV& el) {
                    TV keep = el;
                    keep.owned = false;  // pushed conditionally: retain a copy, `el` is released per iteration
                    ifThen(toBool(callValue(f, {el}), "filter predicate"), [&] { arrPush(res, keep); });
                });
                return res;
            }
            if (m == "each" || m == "for_each") {
                need(1);
                const TV& f = fnArg(0);
                forEachElement(o, [&](llvm::Value*, const TV& el) { callValue(f, {el}); });
                return {nullptr, Ty::voidT()};
            }
            if (m == "reduce") {
                need(2);
                const TV& f = fnArg(1);
                Ty at = args[0].t;
                auto* acc = entryAlloca(llType(at), "acc");
                TV init = args[0];
                init.owned = false;
                b->CreateStore(take(init).v, acc);  // the accumulator holds its own reference
                forEachElement(o, [&](llvm::Value*, const TV& el) {
                    TV curAcc(b->CreateLoad(llType(at), acc), at);
                    storeReplacing(acc, implicitConvert(callValue(f, {curAcc, el}), at, "reduce accumulator"));
                });
                return own(TV(b->CreateLoad(llType(at), acc), at));
            }
            if (m == "find") {
                need(1);
                const TV& f = fnArg(0);
                Ty rt = Ty::optionT(et);
                auto* res = entryAlloca(llType(rt), "found");
                b->CreateStore(noneOf(rt).v, res);
                forEachElement(o, [&](llvm::Value*, const TV& el) {
                    llvm::Value* unset = b->CreateNot(isGood(TV(b->CreateLoad(llType(rt), res), rt)));
                    ifThen(unset, [&] {
                        TV keep = el;
                        keep.owned = false;
                        ifThen(toBool(callValue(f, {el}), "find predicate"),
                               [&] { b->CreateStore(take(someOf(rt, keep)).v, res); });
                    });
                });
                return own(TV(b->CreateLoad(llType(rt), res), rt));
            }
            if (m == "any" || m == "all" || m == "count") {
                need(1);
                const TV& f = fnArg(0);
                bool isAll = m == "all";
                auto* acc = entryAlloca(m == "count" ? (llvm::Type*)i64() : (llvm::Type*)i1(), "acc");
                b->CreateStore(m == "count" ? (llvm::Value*)ci64(0) : (llvm::Value*)b->getInt1(isAll), acc);
                forEachElement(o, [&](llvm::Value*, const TV& el) {
                    llvm::Value* r = toBool(callValue(f, {el}), "predicate");
                    if (m == "count") b->CreateStore(b->CreateAdd(b->CreateLoad(i64(), acc), b->CreateZExt(r, i64())), acc);
                    else if (isAll) b->CreateStore(b->CreateAnd(b->CreateLoad(i1(), acc), r), acc);
                    else b->CreateStore(b->CreateOr(b->CreateLoad(i1(), acc), r), acc);
                });
                if (m == "count") return {b->CreateLoad(i64(), acc), Ty::intT()};
                return {b->CreateLoad(i1(), acc), Ty::boolT()};
            }
            if (m == "index_of") {
                need(1);
                auto* res = entryAlloca(i64(), "idx");
                b->CreateStore(ci64(-1), res);
                forEachElement(o, [&](llvm::Value* idx, const TV& el) {
                    llvm::Value* hit = b->CreateAnd(emitEq(el, args[0], nullptr, nullptr),
                                                    b->CreateICmpEQ(b->CreateLoad(i64(), res), ci64(-1)));
                    b->CreateStore(b->CreateSelect(hit, idx, b->CreateLoad(i64(), res)), res);
                });
                return {b->CreateLoad(i64(), res), Ty::intT()};
            }
            if (m == "sort_by") {
                need(1);
                const TV& f = fnArg(0);
                Ty kt = callResultType(f.t, {et});
                int64_t kind;
                Ty keyStore;
                if (kt.isInt()) { kind = 0; keyStore = Ty::intT(); }
                else if (kt.isFloat()) { kind = 1; keyStore = Ty::floatT(); }
                else if (kt.k == Ty::Str) { kind = 2; keyStore = Ty::strT(); }
                else fail("`sort_by` keys must be numbers or strings, found `" + kt.str() + "`");
                TV copy = arraySlice(o, ci64(0), ci64(0), false);
                TV keys = newArray(keyStore, 0);
                forEachElement(copy, [&](llvm::Value*, const TV& el) {
                    TV k = callValue(f, {el});
                    arrPush(keys, k.t.isNum() ? numCast(k, keyStore) : k);
                });
                call("yen_sort_by_keys", llvm::Type::getVoidTy(*ctx), {ptrTy(), i64(), ptrTy(), i64()},
                     {copy.v, ci64(sizeOf(et)), keys.v, ci64(kind)});
                return copy;
            }
            if (m == "flat_map") {
                need(1);
                const TV& f = fnArg(0);
                Ty rt = callResultType(f.t, {et});
                if (rt.k != Ty::Array) fail("`flat_map` needs a function that returns an array");
                TV res = newArray(*rt.elem, 0);
                forEachElement(o, [&](llvm::Value*, const TV& el) {
                    TV inner = callValue(f, {el});
                    forEachElement(inner, [&](llvm::Value*, const TV& x) { arrPush(res, x); });
                });
                return res;
            }
            if (m == "enumerate") {
                need(0);
                Ty pt = Ty::tupleT({Ty::intT(), et});
                TV res = newArray(pt, 0);
                forEachElement(o, [&](llvm::Value* idx, const TV& el) {
                    llvm::Value* pair = llvm::UndefValue::get(llType(pt));
                    pair = b->CreateInsertValue(b->CreateInsertValue(pair, idx, {0}), el.v, {1});
                    arrPush(res, TV(pair, pt));  // retains the element
                });
                return res;
            }
            if (m == "zip") {
                need(1);
                if (args[0].t.k != Ty::Array) fail("`zip` needs two arrays");
                const Ty& ut = *args[0].t.elem;
                Ty pt = Ty::tupleT({et, ut});
                TV res = newArray(pt, 0);
                llvm::Value* n = b->CreateSelect(b->CreateICmpSLT(arrLen(o.v), arrLen(args[0].v)), arrLen(o.v),
                                                 arrLen(args[0].v));
                forEachElement(o, [&](llvm::Value* idx, const TV& el) {
                    auto* yes = newBB("zip.pair");
                    auto* done = newBB("zip.next");
                    b->CreateCondBr(b->CreateICmpSLT(idx, n), yes, done);
                    b->SetInsertPoint(yes);
                    llvm::Value* other = b->CreateLoad(llType(ut), b->CreateInBoundsGEP(llType(ut), arrData(args[0].v), idx));
                    llvm::Value* pair = llvm::UndefValue::get(llType(pt));
                    pair = b->CreateInsertValue(b->CreateInsertValue(pair, el.v, {0}), other, {1});
                    arrPush(res, TV(pair, pt));
                    b->CreateBr(done);
                    b->SetInsertPoint(done);
                });
                return res;
            }
            if (m == "take" || m == "drop") {
                need(1);
                if (!args[0].t.isInt()) fail("`" + m + "` needs an integer count");
                llvm::Value* n = intCast(args[0].v, args[0].t, Ty::intT());
                llvm::Value* st = m == "take" ? (llvm::Value*)ci64(0) : n;
                llvm::Value* en = m == "take" ? n : (llvm::Value*)ci64(0);
                return arraySlice(o, st, en, m == "take");
            }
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
                return own(TV(b->CreateLoad(llType(et), slot), et));  // moved out of the array
            }
            if (m == "try_pop") {  // Some(last) or None on an empty array
                need(0);
                Ty ot = Ty::optionT(et);
                llvm::Value* res = entryAlloca(llType(ot), "try_pop");
                b->CreateStore(llvm::Constant::getNullValue(llType(ot)), res);
                auto* hasBB = newBB("try_pop.some");
                auto* endBB = newBB("try_pop.end");
                b->CreateCondBr(b->CreateICmpSGT(arrLen(o.v), ci64(0)), hasBB, endBB);
                b->SetInsertPoint(hasBB);
                llvm::Value* slot = call("yen_array_pop_slot", ptrTy(), {ptrTy(), i64(), i64()},
                                         {o.v, ci64(sizeOf(et)), lineConst()});
                llvm::Value* agg = llvm::Constant::getNullValue(llType(ot));
                agg = b->CreateInsertValue(agg, b->getTrue(), {0});
                agg = b->CreateInsertValue(agg, b->CreateLoad(llType(et), slot), {1});  // moved out
                b->CreateStore(agg, res);
                b->CreateBr(endBB);
                b->SetInsertPoint(endBB);
                return own(TV(b->CreateLoad(llType(ot), res), ot));
            }
            if (m == "first" || m == "last") {
                need(0);
                llvm::Value* idx = m == "first" ? (llvm::Value*)ci64(0) : b->CreateSub(arrLen(o.v), ci64(1));
                return loadShared(elemPtr(o, idx), et);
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
                TV sep = args.empty() ? lit("") : toStr(args[0]);
                return rtStr("yen_str_join", {ptrTy(), ptrTy()}, {o.v, sep.v});
            }
            if (m == "slice") {
                if (args.empty() || args.size() > 2) fail("`slice` takes 1 or 2 arguments");
                for (auto& x : args) if (!x.t.isInt()) fail("`slice` bounds must be integers");
                llvm::Value* st = intCast(args[0].v, args[0].t, Ty::intT());
                llvm::Value* en = args.size() == 2 ? intCast(args[1].v, args[1].t, Ty::intT()) : (llvm::Value*)ci64(0);
                return arraySlice(o, st, en, args.size() == 2);
            }
            if (m == "copy") {
                need(0);
                return arraySlice(o, ci64(0), ci64(0), false);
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
            if (m == "upper") { need(0); return rtStr("yen_str_upper", {ptrTy()}, {o.v}); }
            if (m == "lower") { need(0); return rtStr("yen_str_lower", {ptrTy()}, {o.v}); }
            if (m == "trim") { need(0); return rtStr("yen_str_trim", {ptrTy()}, {o.v}); }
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
                return rtStr("yen_str_replace", {ptrTy(), ptrTy(), ptrTy()}, {o.v, strArg(0), strArg(1)});
            }
            if (m == "repeat") {
                need(1);
                return rtStr("yen_str_repeat", {ptrTy(), i64()}, {o.v, intArg(0)});
            }
            if (m == "split") {
                llvm::Value* sep = args.empty() ? strConst(" ") : strArg(0);
                return own(TV(call("yen_str_split", ptrTy(), {ptrTy(), ptrTy()}, {o.v, sep}), Ty::arrayT(Ty::strT())));
            }
            if (m == "chars") {
                need(0);
                return own(TV(call("yen_str_split", ptrTy(), {ptrTy(), ptrTy()}, {o.v, strConst("")}),
                              Ty::arrayT(Ty::strT())));
            }
            if (m == "substring" || m == "slice") {
                if (args.size() < 1 || args.size() > 2) fail("`." + m + "()` takes 1 or 2 arguments");
                llvm::Value* en = args.size() == 2 ? intArg(1) : ci64(0);
                return rtStr("yen_str_slice", {ptrTy(), i64(), i64(), i8()},
                             {o.v, intArg(0), en, llvm::ConstantInt::get(i8(), args.size() == 2)});
            }
            if (m == "char_at") {
                need(1);
                return rtStr("yen_str_char_at", {ptrTy(), i64(), i64()}, {o.v, intArg(0), lineConst()});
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
            if (m == "to_string") return toStr(o);
            if (o.t.isInt() && (m.rfind("wrapping_", 0) == 0 || m.rfind("checked_", 0) == 0)) {
                need(1);
                bool checked = m[0] == 'c';
                std::string opName = m.substr(checked ? 8 : 9);
                BinaryOp op = opName == "add" ? BinaryOp::Add : opName == "sub" ? BinaryOp::Sub : BinaryOp::Mul;
                if (opName != "add" && opName != "sub" && opName != "mul") fail("no method `" + m + "` on `" + o.t.str() + "`");
                TV rhs = args[0].t.isInt() ? numCast(args[0], o.t) : implicitConvert(args[0], o.t, "`" + m + "`");
                if (!checked) {
                    llvm::Value* v = op == BinaryOp::Add ? b->CreateAdd(o.v, rhs.v)
                                   : op == BinaryOp::Sub ? b->CreateSub(o.v, rhs.v) : b->CreateMul(o.v, rhs.v);
                    return {v, o.t};
                }
                llvm::Intrinsic::ID id = op == BinaryOp::Add
                    ? (o.t.sign ? llvm::Intrinsic::sadd_with_overflow : llvm::Intrinsic::uadd_with_overflow)
                    : op == BinaryOp::Sub ? (o.t.sign ? llvm::Intrinsic::ssub_with_overflow : llvm::Intrinsic::usub_with_overflow)
                    : (o.t.sign ? llvm::Intrinsic::smul_with_overflow : llvm::Intrinsic::umul_with_overflow);
                llvm::Value* res = b->CreateCall(llvm::Intrinsic::getDeclaration(mod.get(), id, {o.v->getType()}), {o.v, rhs.v});
                Ty rt = Ty::optionT(o.t);
                llvm::Value* agg = llvm::Constant::getNullValue(llType(rt));
                agg = b->CreateInsertValue(agg, b->CreateNot(b->CreateExtractValue(res, {1})), {0});
                agg = b->CreateInsertValue(agg, b->CreateExtractValue(res, {0}), {1});
                return {agg, rt};
            }
        }
        fail("no method `" + m + "` on `" + o.t.str() + "`");
    }

    // ======================================================================
    // STATEMENTS
    // ======================================================================
    // Each statement releases the temporaries it created when it completes.
    void emitStmt(const Statement* s) {
        if (!s) return;
        if (s->location.line) curLine = s->location.line;
        if (terminated()) startDeadBlock();
        if (!s->label.empty()) pendingLoopLabel = s->label;
        setDebugLine(s->location.line);
        size_t mark = cur->temps.size();
        emitStmtInner(s);
        if (terminated()) cur->temps.resize(mark);  // exits already released them
        else flushTemps(mark);
    }

    void emitStmtInner(const Statement* s) {
        if (auto* p = dynamic_cast<const PrintStmt*>(s)) return emitPrint(p);
        if (auto* l = dynamic_cast<const LetStmt*>(s)) return emitLet(l->name, l->expression.get(),
                                                                      l->typeAnnotation ? &*l->typeAnnotation : nullptr,
                                                                      l->isMutable, l);
        if (auto* c = dynamic_cast<const ConstStmt*>(s)) return emitLet(c->name, c->expression.get(), &c->typeAnnotation, false);
        if (auto* a = dynamic_cast<const AssignStmt*>(s)) {
            VarRef r;
            if (!lookupVar(a->name, r)) fail("cannot find value `" + a->name + "` in this scope");
            if (!r.mut) failImmutable(a->name, r);
            TV v = emitAs(a->expression.get(), r.t, "assignment to `" + a->name + "`");
            storeReplacing(r.ptr, v);
            return;
        }
        if (auto* ca = dynamic_cast<const CompoundAssignStmt*>(s)) {
            VarRef r;
            if (!lookupVar(ca->name, r)) fail("cannot find value `" + ca->name + "` in this scope");
            if (!r.mut) failImmutable(ca->name, r);
            TV curV = loadVar(r, ca->name);
            TV rhs = r.t.isNum() && (isIntLiteral(ca->expression.get()) || isFloatLiteral(ca->expression.get()))
                         && !(r.t.isInt() && isFloatLiteral(ca->expression.get()))
                         ? emitAs(ca->expression.get(), r.t, "compound assignment")
                         : emitExpr(ca->expression.get());
            TV res = binaryValues(ca->op, curV, rhs, nullptr, ca->expression.get());
            storeReplacing(r.ptr, implicitConvert(res, r.t, "compound assignment to `" + ca->name + "`"));
            return;
        }
        if (auto* inc = dynamic_cast<const IncrementStmt*>(s)) {
            VarRef r;
            if (!lookupVar(inc->name, r)) fail("cannot find value `" + inc->name + "` in this scope");
            if (!r.mut) failImmutable(inc->name, r);
            llvm::Value* v = b->CreateLoad(llType(r.t), r.ptr);
            if (r.t.isInt()) {
                auto* one = llvm::ConstantInt::get(v->getType(), 1);
                v = intArith(inc->isIncrement ? BinaryOp::Add : BinaryOp::Sub, v, one, r.t);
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
            if (typeOfNow(st->object.get()).k == Ty::Class) {
                TV obj = emitExpr(st->object.get());
                auto setter = findAccessor(obj.t.name, field, true);
                if (setter.second) {
                    std::vector<TV> as{emitExpr(st->value.get())};
                    callInstance(setter.second, setter.first, obj.v, as);
                    return;
                }
                Ty ft;
                llvm::Value* p = classFieldPtr(obj, field, ft);
                storeReplacing(p, emitAs(st->value.get(), ft, "field `" + field + "`"));
                return;
            }
            LV base = emitLValue(st->object.get());
            if (base.t.k == Ty::Tuple) {
                VarRef root;
                if (!base.owningRoot || (lookupVar(base.rootName, root) && !root.mut))
                    fail("cannot assign to `" + base.rootName + "." + field + "`: `" + base.rootName +
                         "` is immutable (declare it with `var`)");
                size_t idx = tupleIndex(base.t, field);
                TV v = emitAs(st->value.get(), base.t.elems[idx], "tuple element");
                storeReplacing(b->CreateStructGEP(llType(base.t), base.ptr, (unsigned)idx), v);
                return;
            }
            if (base.t.k != Ty::Struct) fail("cannot set field `" + field + "` on `" + base.t.str() + "`");
            if (!base.owningRoot)
                fail("cannot assign to a field of `" + base.rootName +
                     "`: captured variables and pattern bindings are read-only");
            auto& si = structInfo(base.t.name);
            int idx = si.fieldIndex(field);
            if (idx < 0) fail("struct `" + base.t.name + "` has no field `" + field + "`");
            TV v = emitAs(st->value.get(), si.types[idx], "field `" + field + "`");
            storeReplacing(b->CreateStructGEP(si.llty, base.ptr, idx), v);
            return;
        }
        if (auto* ia = dynamic_cast<const IndexAssignStmt*>(s)) {
            TV o = emitExpr(ia->listExpr.get());
            if (o.t.k == Ty::Map) {
                llvm::Value* key = mapKey(ia->indexExpr.get());
                TV v = emitAs(ia->valueExpr.get(), *o.t.elem, "map value");
                storeReplacing(mapPutSlot(o, key), v);
                return;
            }
            if (o.t.k == Ty::Str) fail("strings are immutable; build a new string instead");
            if (o.t.k != Ty::Array) fail("cannot index-assign into `" + o.t.str() + "`");
            llvm::Value* idx = indexValue(ia->indexExpr.get());
            TV v = emitAs(ia->valueExpr.get(), *o.t.elem, "array element");
            storeReplacing(elemPtr(o, idx), v);  // bounds-checked after evaluating the value
            return;
        }
        if (auto* bl = dynamic_cast<const BlockStmt*>(s)) {
            pushScope();
            for (size_t i = 0; i < bl->statements.size(); ++i) {
                auto* l = dynamic_cast<const LetStmt*>(bl->statements[i].get());
                if (l && !l->typeAnnotation && !terminated()) {
                    Ty t = literalShape(l->expression.get(), typeOfNow(l->expression.get()));
                    if (incompleteType(t)) {
                        Ty r = refineFromUses(l->name, t, restOf(bl->statements, i + 1), envFromCurrent());
                        if (r.known()) letHints[l] = r;
                    }
                }
                emitStmt(bl->statements[i].get());
            }
            popScope();
            return;
        }
        if (auto* i = dynamic_cast<const IfStmt*>(s)) return emitIf(i);
        if (auto* w = dynamic_cast<const WhileStmt*>(s)) return emitWhile(w->condition.get(), w->body.get(), false);
        if (auto* d = dynamic_cast<const DoWhileStmt*>(s)) return emitWhile(d->condition.get(), d->body.get(), true);
        if (auto* lp = dynamic_cast<const LoopStmt*>(s)) return emitWhile(nullptr, lp->body.get(), false);
        if (auto* f = dynamic_cast<const ForStmt*>(s)) return emitFor(f);
        if (auto* fd = dynamic_cast<const ForDestructureStmt*>(s)) return emitForDestructure(fd);
        if (auto* dl = dynamic_cast<const DestructureLetStmt*>(s)) {
            TV v = emitExpr(dl->expression.get());
            bindDestructure(dl->names, v, dl->isMutable);
            return;
        }
        if (auto* od = dynamic_cast<const ObjectDestructureLetStmt*>(s)) {
            // let {x, y} = point;  (struct or class fields, copied into locals)
            TV v = emitExpr(od->expression.get());
            if (v.t.k == Ty::Struct) {
                auto& si = structInfo(v.t.name);
                llvm::Value* p = pinToSlot(v);
                for (auto& f : od->fieldNames) {
                    int i = si.fieldIndex(f);
                    if (i < 0) fail("struct `" + v.t.name + "` has no field `" + f + "`");
                    const Ty& ft = si.types[(size_t)i];
                    bindName(f, TV(b->CreateLoad(llType(ft), b->CreateStructGEP(si.llty, p, (unsigned)i)), ft),
                             od->isMutable);
                }
                return;
            }
            if (v.t.k == Ty::Class) {
                for (auto& f : od->fieldNames) {
                    if (fixedClass(v.t.name).fieldIndex(f) < 0)
                        fail("class `" + v.t.name + "` has no field `" + f + "`");
                    Ty ft;
                    llvm::Value* p = classFieldPtr(v, f, ft);
                    bindName(f, TV(b->CreateLoad(llType(ft), p), ft), od->isMutable);
                }
                return;
            }
            fail("`let {...} =` needs a struct or a class, not `" + v.t.str() + "`");
        }
        if (auto* rp = dynamic_cast<const RepeatStmt*>(s)) return emitRepeat(rp);
        if (dynamic_cast<const BreakStmt*>(s) || dynamic_cast<const ContinueStmt*>(s)) {
            auto* bs = dynamic_cast<const BreakStmt*>(s);
            bool isBreak = bs != nullptr;
            const std::string& target = bs ? bs->target : dynamic_cast<const ContinueStmt*>(s)->target;
            if (cur->loops.empty()) fail(std::string("`") + (isBreak ? "break" : "continue") + "` outside of a loop");
            size_t li = cur->loops.size() - 1;
            if (!target.empty()) {
                while (li > 0 && cur->loops[li].label != target) --li;
                if (cur->loops[li].label != target) fail("no enclosing loop is named `" + target + "`");
            }
            LoopCtx& lc = cur->loops[li];
            emitReleaseTempsAbove(lc.tempMark);
            unwindTo(lc.depth);
            if (!terminated()) b->CreateBr(isBreak ? lc.brk : lc.cont);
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
            raise(toStr(emitExpr(th->expression.get())));
            return;
        }
        if (auto* f = dynamic_cast<const FunctionStmt*>(s)) {
            // Nested function declaration: functions cannot capture, so it is global.
            if (functions.count(f->name) && functions[f->name] != f)
                fail("function `" + f->name + "` is defined more than once");
            functions[f->name] = f;
            return;
        }
        if (auto* tc = dynamic_cast<const TryCatchStmt*>(s)) return emitTryCatch(tc);
        if (auto* gs = dynamic_cast<const GoStmt*>(s)) return emitGo(gs);
        if (auto* sel = dynamic_cast<const SelectStmt*>(s)) return emitSelect(sel);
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
        call("yen_print", llvm::Type::getVoidTy(*ctx), {ptrTy()}, {toStr(v).v});
    }

    std::map<const LetStmt*, Ty> letHints;  // types completed from later uses

    void emitLet(const std::string& name, const Expression* init, const std::string* ann, bool mut,
                 const LetStmt* decl = nullptr) {
        TV v;
        auto hint = decl ? letHints.find(decl) : letHints.end();
        if (ann) {
            Ty t = parseType(*ann);
            v = emitAs(init, t, "declaration of `" + name + "`");
        } else if (hint != letHints.end()) {
            Ty t = hint->second;
            letHints.erase(hint);
            v = emitAs(init, t, "declaration of `" + name + "`");
        } else if (cur->isMain && cur->scopes.size() == 1 && globals.count(name) && globals[name].t.known()) {
            v = emitAs(init, globals[name].t, "declaration of `" + name + "`");
        } else {
            v = emitExpr(init);
        }
        if (v.t.k == Ty::Void) fail("cannot bind `" + name + "` to an expression with no value");
        if (cur->isMain && cur->scopes.size() == 1) {
            auto g = globals.find(name);
            if (g != globals.end()) {
                storeReplacing(g->second.gv, implicitConvert(v, g->second.t, "declaration of `" + name + "`"));
                return;
            }
        }
        defineLocal(name, v, mut);
    }

    // Evaluates a condition and releases its temporaries before branching.
    llvm::Value* emitCondition(const Expression* e, const std::string& what) {
        size_t mark = cur->temps.size();
        llvm::Value* c = toBool(emitExpr(e), what);
        flushTemps(mark);
        return c;
    }

    void emitIf(const IfStmt* i) {
        llvm::Value* c = emitCondition(i->condition.get(), "`if` condition");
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
        if (cond) b->CreateCondBr(emitCondition(cond, "loop condition"), bodyBB, endBB);
        else b->CreateBr(bodyBB);
        b->SetInsertPoint(bodyBB);
        pushLoop({endBB, condBB, cur->scopes.size(), cur->temps.size()});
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
        pushLoop({endBB, stepBB, cur->scopes.size() - 1, cur->temps.size()});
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
        emitForIn(f->iterable.get(), f->body.get(), [&](const TV& el) { defineLocal(f->var, el, false); }, false);
    }

    // for (a, b) in tuples / arrays, and for (key, value) in map.
    void emitForDestructure(const ForDestructureStmt* fd) {
        emitForIn(fd->iterable.get(), fd->body.get(),
                  [&](const TV& el) { bindDestructure(fd->vars, el, false); }, fd->vars.size() == 2);
    }

    // Iterates an array (or a map's keys, or a string's characters), binding
    // each element with `bind`. With `mapPairs`, a map yields (key, value).
    void emitForIn(const Expression* iterable, const Statement* body, const std::function<void(const TV&)>& bind,
                   bool mapPairs) {
        TV coll = emitExpr(iterable);
        if (coll.t.k == Ty::Chan) return emitChanLoop(coll, body, bind);
        if (coll.t.k == Ty::Set)  // its elements, in insertion order
            coll = own(TV(call("yen_map_values", ptrTy(), {ptrTy(), ptrTy()}, {coll.v, retainSlotOrNull(*coll.t.elem)}),
                          Ty::arrayT(*coll.t.elem)));
        TV vals;
        if (coll.t.k == Ty::Map && mapPairs) {
            Ty vt = *coll.t.elem;
            vals = own(TV(call("yen_map_values", ptrTy(), {ptrTy(), ptrTy()}, {coll.v, retainSlotOrNull(vt)}),
                          Ty::arrayT(vt)));
        }
        if (coll.t.k == Ty::Map)
            coll = own(TV(call("yen_map_keys", ptrTy(), {ptrTy()}, {coll.v}), Ty::arrayT(Ty::strT())));
        if (coll.t.k == Ty::Str)
            coll = own(TV(call("yen_str_split", ptrTy(), {ptrTy(), ptrTy()}, {coll.v, strConst("")}),
                          Ty::arrayT(Ty::strT())));
        // Keep the collection alive for the whole loop, even if the body
        // reassigns the variable it came from.
        if (hasRC(coll.t)) coll = own(take(coll));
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
        if (vals.v) {
            const Ty& vt = *vals.t.elem;
            llvm::Value* val = b->CreateLoad(llType(vt), b->CreateInBoundsGEP(llType(vt), arrData(vals.v), idx));
            Ty pt = Ty::tupleT({et, vt});
            llvm::Value* pair = llvm::UndefValue::get(llType(pt));
            pair = b->CreateInsertValue(b->CreateInsertValue(pair, el, {0}), val, {1});
            bind(TV(pair, pt));  // borrowed from the key/value arrays
        } else {
            bind(TV(el, et));  // retained for the iteration
        }
        pushLoop({endBB, stepBB, cur->scopes.size() - 1, cur->temps.size()});
        emitStmt(body);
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
            emitReturnPath(TV());
            return;
        }
        if (cur->ret.k == Ty::Void) {
            if (r->value) {
                TV v = emitExpr(r->value.get());
                if (v.t.k != Ty::Void) fail("`" + cur->displayName + "` does not return a value; remove the value or add `-> " + v.t.str() + "`");
            }
            emitReturnPath(TV());
        } else {
            if (!r->value) fail("`" + cur->displayName + "` must return a value of type `" + cur->ret.str() + "`");
            TV v = take(emitAs(r->value.get(), cur->ret, "return value"));  // the caller receives +1
            emitReturnPath(v);
        }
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

    // Emits the checks for pattern `p` against `subj`: falls through when it
    // matches (with its variables bound in the current scope), jumps to `failBB`
    // otherwise. Payloads are only read after their tag has been checked.
    void condOrFail(llvm::Value* cond, llvm::BasicBlock* failBB) {
        auto* cont = newBB("pat.ok");
        b->CreateCondBr(cond, cont, failBB);
        b->SetInsertPoint(cont);
    }

    static bool bindsNames(const Pattern* p) {
        if (dynamic_cast<const VariablePattern*>(p)) return true;
        if (auto* g = dynamic_cast<const GuardedPattern*>(p)) return bindsNames(g->pattern.get());
        if (auto* v = dynamic_cast<const VariantPattern*>(p)) {
            for (auto& a : v->args) if (bindsNames(a.get())) return true;
        }
        if (auto* sp = dynamic_cast<const StructPattern*>(p)) {
            for (auto& f : sp->fields) if (bindsNames(f.second.get())) return true;
        }
        if (auto* o = dynamic_cast<const OrPattern*>(p)) {
            for (auto& a : o->patterns) if (bindsNames(a.get())) return true;
        }
        return false;
    }

    void matchPattern(const Pattern* p, const TV& subj, llvm::BasicBlock* failBB) {
        if (dynamic_cast<const WildcardPattern*>(p)) return;
        if (auto* v = dynamic_cast<const VariablePattern*>(p)) {
            // Borrowed from the matched value, which the match keeps alive.
            defineLocal(v->name, subj, false, /*owning=*/false);
            return;
        }
        if (auto* g = dynamic_cast<const GuardedPattern*>(p)) {
            matchPattern(g->pattern.get(), subj, failBB);
            condOrFail(emitCondition(g->guard.get(), "match guard"), failBB);
            return;
        }
        if (auto* o = dynamic_cast<const OrPattern*>(p)) {
            if (bindsNames(o)) fail("variables cannot be bound inside `|` patterns");
            auto* okBB = newBB("or.ok");
            for (auto& alt : o->patterns) {
                auto* next = newBB("or.next");
                matchPattern(alt.get(), subj, next);
                b->CreateBr(okBB);
                b->SetInsertPoint(next);
            }
            b->CreateBr(failBB);
            b->SetInsertPoint(okBB);
            return;
        }
        if (dynamic_cast<const LiteralPattern*>(p) || dynamic_cast<const RangePattern*>(p)) {
            condOrFail(patternTest(p, subj), failBB);
            return;
        }
        if (auto* vp = dynamic_cast<const VariantPattern*>(p)) {
            std::vector<TV> fields;
            if (vp->enumName.empty()) {
                const std::string& v = vp->variant;
                bool opt = subj.t.k == Ty::Option, res = subj.t.k == Ty::Result;
                if ((v == "Some" || v == "None") && !opt)
                    fail("pattern `" + v + "` needs an Option, but the value is `" + subj.t.str() + "`");
                if ((v == "Ok" || v == "Err") && !res)
                    fail("pattern `" + v + "` needs a Result, but the value is `" + subj.t.str() + "`");
                llvm::Value* good = isGood(subj);
                condOrFail(v == "Some" || v == "Ok" ? good : b->CreateNot(good), failBB);
                if (v == "Some" || v == "Ok") fields.push_back(payload(subj));
                else if (v == "Err") fields.push_back(errPayload(subj));
            } else {
                std::string en = patternEnum(vp->enumName, subj.t);
                if (subj.t.k != Ty::Enum || subj.t.name != en)
                    fail("pattern `" + vp->enumName + "." + vp->variant + "` does not match a value of type `" +
                         subj.t.str() + "`");
                auto& ei = enums[en];
                int idx = ei.variantIndex(vp->variant);
                if (idx < 0) fail("enum `" + vp->enumName + "` has no variant `" + vp->variant + "`");
                condOrFail(b->CreateICmpEQ(enumTag(subj), ci64(idx)), failBB);
                fields = enumFields(subj, idx);
            }
            if (!vp->args.empty() && vp->args.size() != fields.size())
                fail("pattern `" + (vp->enumName.empty() ? "" : vp->enumName + ".") + vp->variant + "` has " +
                     std::to_string(vp->args.size()) + " field(s), but the variant has " + std::to_string(fields.size()));
            for (size_t i = 0; i < vp->args.size(); ++i) matchPattern(vp->args[i].get(), fields[i], failBB);
            return;
        }
        if (auto* sp = dynamic_cast<const StructPattern*>(p)) {
            if (subj.t.k != Ty::Struct || subj.t.name != sp->structName)
                fail("pattern `" + sp->structName + " { ... }` does not match a value of type `" + subj.t.str() + "`");
            auto& si = structInfo(sp->structName);
            for (auto& [f, sub] : sp->fields) {
                int idx = si.fieldIndex(f);
                if (idx < 0) fail("struct `" + sp->structName + "` has no field `" + f + "`");
                matchPattern(sub.get(), TV(b->CreateExtractValue(subj.v, {(unsigned)idx}), si.types[idx]), failBB);
            }
            return;
        }
        fail("this pattern kind is not supported by yenc yet");
    }

    // ---- exhaustiveness for enums, Option, Result and bool
    static bool irrefutable(const Pattern* p) {
        return dynamic_cast<const WildcardPattern*>(p) || dynamic_cast<const VariablePattern*>(p);
    }

    bool collectCovered(const Pattern* p, std::set<std::string>& covered) {
        if (irrefutable(p)) return true;
        if (auto* o = dynamic_cast<const OrPattern*>(p)) {
            bool all = false;
            for (auto& a : o->patterns) all = collectCovered(a.get(), covered) || all;
            return all;
        }
        if (auto* vp = dynamic_cast<const VariantPattern*>(p)) {
            bool full = true;
            for (auto& a : vp->args) full = full && irrefutable(a.get());
            if (full) covered.insert(vp->variant);
        }
        if (auto* l = dynamic_cast<const LiteralPattern*>(p)) {
            if (l->value.holds_alternative<bool>()) covered.insert(l->value.get<bool>() ? "true" : "false");
        }
        return false;
    }

    void checkExhaustive(const MatchStmt* m, const Ty& t) {
        std::vector<std::string> required;
        std::string prefix;
        if (t.k == Ty::Option) required = {"Some", "None"};
        else if (t.k == Ty::Result) required = {"Ok", "Err"};
        else if (t.k == Ty::Bool) required = {"true", "false"};
        else if (t.k == Ty::Enum) { required = enums[t.name].variants; prefix = enumDisplay(t.name) + "."; }
        else return;
        std::set<std::string> covered;
        for (auto& arm : m->arms)
            if (collectCovered(arm.pattern.get(), covered)) return;
        std::string missing;
        for (auto& r : required)
            if (!covered.count(r)) missing += (missing.empty() ? "`" : ", `") + prefix + r + "`";
        if (!missing.empty())
            fail("non-exhaustive match on `" + t.str() + "`: " + missing + " not covered (add the arm(s) or `_ =>`)");
    }

    void emitMatch(const MatchStmt* m) {
        TV subj = emitExpr(m->expr.get());
        if (hasRC(subj.t)) subj = own(take(subj));  // alive for every arm
        checkExhaustive(m, subj.t);
        auto* endBB = newBB("match.end");
        for (auto& arm : m->arms) {
            auto* nextBB = newBB("arm.next");
            pushScope();
            matchPattern(arm.pattern.get(), subj, nextBB);
            emitStmt(arm.body.get());
            popScope();
            if (!terminated()) b->CreateBr(endBB);
            b->SetInsertPoint(nextBB);
        }
        // Nothing matched: same as the interpreter, this is a runtime error.
        emitPanic(strConst("no pattern matched the value in `match`"));
        b->SetInsertPoint(endBB);
    }

    void emitSwitch(const SwitchStmt* sw) {
        TV subj = emitExpr(sw->expr.get());
        if (hasRC(subj.t)) subj = own(take(subj));
        auto* endBB = llvm::BasicBlock::Create(*ctx, "switch.end", cur->fn);
        for (auto& [val, body] : sw->cases) {
            auto* bodyBB = llvm::BasicBlock::Create(*ctx, "case.body", cur->fn);
            auto* nextBB = llvm::BasicBlock::Create(*ctx, "case.next", cur->fn);
            size_t mark = cur->temps.size();
            TV cv = subj.t.isNum() && isIntLiteral(val.get()) ? emitAs(val.get(), subj.t, "case") : emitExpr(val.get());
            llvm::Value* eq = emitEq(subj, cv, nullptr, val.get());
            flushTemps(mark);
            b->CreateCondBr(eq, bodyBB, nextBB);
            b->SetInsertPoint(bodyBB);
            emitScoped(body.get());
            if (!terminated()) b->CreateBr(endBB);
            b->SetInsertPoint(nextBB);
        }
        if (sw->defaultCase) emitScoped(sw->defaultCase.get());
        if (!terminated()) b->CreateBr(endBB);
        b->SetInsertPoint(endBB);
    }

    // Calls to a variadic function pass the extra arguments as one array:
    // sum(1, 2, ...xs) becomes sum([1, 2, ...xs]); sum(...xs) passes xs itself.
    void packVariadicCalls(const std::vector<std::unique_ptr<Statement>>& program) {
        Prefixer px{*this, "", {}};
        px.onCall = [&](CallExpr* c) {
            auto* v = dynamic_cast<VariableExpr*>(c->callee.get());
            if (!v) return;
            auto it = functions.find(v->name);
            if (it == functions.end() || !it->second->variadic) return;
            for (auto& nm : c->argumentNames)
                if (!nm.empty()) { curLine = c->location.line; fail("a variadic function cannot take named arguments"); }
            size_t fixed = it->second->parameters.size() - 1;
            if (c->arguments.size() < fixed) return;  // reported as a missing argument
            if (c->arguments.size() == fixed + 1) {
                if (auto* sp = dynamic_cast<SpreadExpr*>(c->arguments.back().get())) {
                    c->arguments.back() = std::move(sp->expression);  // f(...xs): pass the array
                    return;
                }
            }
            std::vector<std::unique_ptr<Expression>> rest;
            for (size_t i = fixed; i < c->arguments.size(); ++i) rest.push_back(std::move(c->arguments[i]));
            c->arguments.resize(fixed);
            auto list = std::make_unique<ListExpr>(std::move(rest));
            list->location = c->location;
            c->arguments.push_back(std::move(list));
            if (c->argumentNames.size() > c->arguments.size()) c->argumentNames.resize(c->arguments.size());
        };
        for (auto& st : program) px.stmt(st.get());
        for (auto& ast : importedAsts) for (auto& st : ast) px.stmt(st.get());
    }

    // ======================================================================
    // PROGRAM
    // ======================================================================
    bool generate(const std::vector<std::unique_ptr<Statement>>& program) {
        try {
            initDebugInfo();
            collect(program, true);
            packVariadicCalls(program);
            // Built-in types of the standard library (unless the program declares them).
            if (!structs.count("HttpRequest") && !structs.count("HttpResponse") && !classes.count("HttpRequest")) {
                static const char* prelude =
                    "struct HttpRequest { client: int; method: string; path: string; headers: {string: string}; body: string; }\n"
                    "struct HttpResponse { status: int; body: string; headers: {string: string}; }\n";
                Lexer lx(prelude);
                auto toks = lx.tokenize();
                Parser pp(toks);
                importedAsts.push_back(pp.parse());
                collect(importedAsts.back(), false);
            }
            resolveDeclarations();
            computeThrows();

            // Top-level variables become globals so functions can use them.
            Env genv;
            genv.scopes.emplace_back();
            // Static class fields are globals named `Class.field`.
            std::vector<std::string> classList = classOrder;  // typing statics may instantiate classes
            for (auto& cname : classList) {
                for (auto& [fname, init] : classes[cname].decl->staticFields) {
                    curLine = classes[cname].decl->location.line;
                    Ty t = inferExpr(init.get(), genv);
                    if (!t.known()) fail("cannot infer the type of static field `" + cname + "." + fname + "`");
                    std::string gname = cname + "." + fname;
                    auto* gv = new llvm::GlobalVariable(*mod, llType(t), false, llvm::GlobalValue::InternalLinkage,
                                                        llvm::Constant::getNullValue(llType(t)), gname);
                    globals[gname] = GlobalVar{gv, t, true};
                    globalTypes[gname] = t;
                    staticInits.push_back({gname, init.get()});
                }
            }
            for (const Statement* s : mainStmts) {
                curLine = s->location.line;
                std::string name;
                Ty t;
                bool mut = false;
                if (auto* l = dynamic_cast<const LetStmt*>(s)) {
                    name = l->name;
                    mut = l->isMutable;
                    t = l->typeAnnotation ? parseType(*l->typeAnnotation) : inferExpr(l->expression.get(), genv);
                    if (!l->typeAnnotation) t = literalShape(l->expression.get(), t);
                    if (!l->typeAnnotation && incompleteType(t)) {
                        std::vector<const Statement*> rest;
                        bool after = false;
                        for (const Statement* m : mainStmts) {
                            if (after) rest.push_back(m);
                            if (m == s) after = true;
                        }
                        t = refineFromUses(name, t, rest, genv);
                    }
                } else if (auto* c = dynamic_cast<const ConstStmt*>(s)) {
                    name = c->name;
                    t = parseType(c->typeAnnotation);
                } else if (dynamic_cast<const DestructureLetStmt*>(s) || dynamic_cast<const ObjectDestructureLetStmt*>(s)) {
                    // let (a, b) = ... / let {x, y} = ...: each name is a global
                    std::vector<std::pair<std::string, Ty>> bound;
                    bool dmut = false;
                    if (auto* dl = dynamic_cast<const DestructureLetStmt*>(s)) {
                        dmut = dl->isMutable;
                        auto ts = destructTypes(inferExpr(dl->expression.get(), genv), dl->names.size(), false);
                        for (size_t i = 0; i < dl->names.size(); ++i)
                            if (dl->names[i] != "_") bound.push_back({dl->names[i], i < ts.size() ? ts[i] : Ty::unknown()});
                    } else {
                        auto* od = dynamic_cast<const ObjectDestructureLetStmt*>(s);
                        dmut = od->isMutable;
                        Env tmp = genv;
                        tmp.scopes.emplace_back();
                        inferStmt(od, tmp);
                        for (auto& f : od->fieldNames) bound.push_back({f, tmp.scopes.back()[f]});
                    }
                    for (auto& [bn, bt] : bound) {
                        if (!bt.known()) continue;  // reported when the statement is emitted
                        if (globals.count(bn)) {
                            if (globals[bn].t != bt) fail("top-level `" + bn + "` is redeclared with a different type");
                            continue;
                        }
                        auto* gv = new llvm::GlobalVariable(*mod, llType(bt), false, llvm::GlobalValue::InternalLinkage,
                                                            llvm::Constant::getNullValue(llType(bt)), bn);
                        globals[bn] = GlobalVar{gv, bt, dmut};
                        globalTypes[bn] = bt;
                        noteType(bn, bt);
                    }
                    continue;
                } else {
                    continue;
                }
                if (!t.known() || t.k == Ty::Void) {
                    if (auto* l = dynamic_cast<const LetStmt*>(s)) {
                        auto* li = dynamic_cast<const ListExpr*>(l->expression.get());
                        if (li && li->elements.empty())
                            fail("cannot infer the element type of `[]`; annotate it (e.g. `let " + name + ": [int] = [];`)");
                        if (t.k == Ty::Option)
                            fail("cannot infer the type of `" + name + "` from `None`; annotate it (e.g. `let " + name +
                                 ": Option<int> = None;`)");
                        if (dynamic_cast<const MapExpr*>(l->expression.get()))
                            fail("cannot infer the value type of `" + name + "`; annotate it (e.g. `let " + name +
                                 ": {string: int} = {};`)");
                        if (auto* call = dynamic_cast<const CallExpr*>(l->expression.get())) {
                            auto* cv = dynamic_cast<const VariableExpr*>(call->callee.get());
                            if (cv && cv->name == "chan" && !functions.count("chan"))
                                fail("cannot infer the element type of channel `" + name + "`; write `chan<int>(...)` "
                                     "or annotate it (e.g. `let " + name + ": Chan<int> = chan(10);`)");
                            if (cv && structs.count(cv->name) && structs[cv->name].generic) {
                                std::vector<Ty> argTys;
                                for (auto& a : call->arguments) argTys.push_back(inferExpr(a.get(), genv));
                                ctorStruct(cv->name, call, argTys, nullptr, true);  // explains what is missing
                            }
                        }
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
                globalTypes[name] = t;  // globals are read directly, never captured
                noteType(name, t);
            }

            // main(): only when the file has executable top-level code, so a
            // file of declarations compiles to a linkable library object.
            bool hasMain = !mainStmts.empty();
            FnCtx mc;
            if (hasMain) {
                auto* mainTy = llvm::FunctionType::get(i32(), {i32(), ptrTy()}, false);
                auto* mainF = llvm::Function::Create(mainTy, llvm::Function::ExternalLinkage, "main", mod.get());
                mc.fn = mainF;
                mc.isMain = true;
                mc.ret = Ty::intT(32);
                mc.displayName = "main";
                cur = &mc;
                b->SetInsertPoint(llvm::BasicBlock::Create(*ctx, "entry", mainF));
                call("yen_set_args", llvm::Type::getVoidTy(*ctx), {i32(), ptrTy()}, {mainF->getArg(0), mainF->getArg(1)});
                beginDebugFunction(mc, "main", mainStmts.front()->location.line);
                pushScope();
            }

            // Eagerly compile fully annotated (and exported) functions so their
            // errors surface even when unused, and exports exist for linking.
            for (auto& [name, fn] : functions) {
                bool typed = fn->parameterTypes.size() == fn->parameters.size() && fn->typeParams.empty();
                for (auto& pt : fn->parameterTypes) if (pt.empty()) typed = false;
                if (typed && fn->body) {
                    getInstance(fn, "", false, {});
                } else if (exported.count(fn)) {
                    curLine = fn->location.line;
                    fail("exported function `" + name + "` must annotate all parameter types");
                }
            }

            if (hasMain) {
                for (auto& [gname, init] : staticInits) {
                    size_t mark = cur->temps.size();
                    storeReplacing(globals[gname].gv, emitAs(init, globals[gname].t, "static field `" + gname + "`"));
                    flushTemps(mark);
                }
                for (const Statement* s : mainStmts) emitStmt(s);
                if (!terminated()) {
                    popScope();
                    // Release globals so every object is freed before exit.
                    for (auto& [gname, g] : globals)
                        if (!terminated() && hasRC(g.t))
                            releaseValue(TV(b->CreateLoad(llType(g.t), g.gv), g.t));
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

        finishClassNames();
        if (dib) dib->finalize();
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
        // YENC_SANITIZE=1 links the runtime with AddressSanitizer: every
        // retain/release goes through it, so double frees and use-after-free
        // in generated code are reported.
        // YENC_SANITIZE=thread uses ThreadSanitizer instead (goroutines).
        const char* san = std::getenv("YENC_SANITIZE");
        std::string sanFlags;
        if (san && *san && *san != '0')
            sanFlags = std::string(san) == "thread" ? " -g -fsanitize=thread" : " -g -fsanitize=address";
        std::string rxSrc = path + ".yenrx.cpp";
        std::string rxPart;
        if (usesRegex) {
            std::ofstream xf(rxSrc);
            xf << YEN_RUNTIME_REGEX_SOURCE;
#ifdef __APPLE__
            rxPart = " -x c++ " + shellQuote(rxSrc) + " -x none -lc++";
#else
            rxPart = " -x c++ " + shellQuote(rxSrc) + " -x none -lstdc++";
#endif
        }
        std::string curlFlags = usesCurl ? " -DYEN_WITH_CURL" : "";
        std::string cmd = compiler + " -O2 -w" + sanFlags + curlFlags + " -o " + shellQuote(path) + " " + shellQuote(obj) +
                          " -x c " + shellQuote(rtSrc) + rxPart + " -x none -lm -lpthread" + (usesCurl ? " -lcurl" : "");
        for (auto& f : linkFlags) cmd += " " + f;
        int rc = std::system(cmd.c_str());
#ifdef __APPLE__
        // macOS keeps DWARF in the object file; collect it before deleting it.
        if (rc == 0 && debugInfo)
            std::system(("dsymutil " + shellQuote(path) + " 2>/dev/null").c_str());
#endif
        std::remove(obj.c_str());
        std::remove(rtSrc.c_str());
        if (usesRegex) std::remove(rxSrc.c_str());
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
void LLVMCodeGen::addPackage(const std::string& name, const std::string& entryFile) { impl->packages[name] = entryFile; }
const std::vector<LLVMCodeGen::TypeNote>& LLVMCodeGen::typeNotes() const { return impl->typeNotes; }
void LLVMCodeGen::setOverflowChecks(bool enable) { impl->overflowChecks = enable; }

void LLVMCodeGen::setNativeCPU(bool enable) {
    impl->nativeCPU = enable;
    impl->createTargetMachine();
}

} // namespace yen

#endif // HAVE_LLVM
