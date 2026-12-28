#include "nox/codegen.hpp"

#include <algorithm>
#include <format>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <variant>

namespace nox {

namespace {

template <class... Ts>
struct Overloaded : Ts... {
    using Ts::operator()...;
};

bool has_effect(const std::vector<std::string>& effects, std::string_view name) {
    return std::any_of(effects.begin(), effects.end(), [&](const std::string& e) { return e == name; });
}

std::string escape_cpp_string(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (char c : s) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"': out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\0': out += "\\0"; break;
            default: out.push_back(c); break;
        }
    }
    out.push_back('"');
    return out;
}

class Emitter {
public:
    explicit Emitter(DiagnosticEngine& diag, const SourceFile* source = nullptr, const CppCodegenOptions& options = {})
        : diag_(diag), source_(source), options_(options) {}

    void emit_line_directive(SourceSpan span) {
        if (!source_ || (span.start == 0 && span.length == 0)) return;
        const std::size_t line = source_->locate(span.start).line;
        if (line == 0 || line == last_emitted_line_) return;
        last_emitted_line_ = line;
        out_ += std::format("#line {} {}\n", line, escape_cpp_string(source_->name()));
    }

    std::expected<std::string, std::string> emit(const Program& program) {
        // Pass 1: Collect type kinds (struct vs class/component) and enum names
        for (const auto& stmt : program.statements) {
            if (const auto* td = std::get_if<TypeDeclStmt>(&stmt->node)) {
                if (!td->type_params.empty()) continue;
                if (td->kind == TypeDeclKind::Struct) {
                    struct_types_.insert(td->name);
                } else {
                    class_types_.insert(td->name);
                    if (td->interfaces.size() > 1) {
                        uses_multi_iface_ = true;
                    }
                }
                for (const auto& m : td->methods) {
                    if (has_effect(m.effects, "suspends")) {
                        suspends_methods_.insert(m.name);
                    }
                }
            } else if (const auto* ed = std::get_if<EnumDeclStmt>(&stmt->node)) {
                enum_types_.insert(ed->name);
                if (!ed->variant_payloads.empty()) {
                    tagged_enum_types_.insert(ed->name);
                }
            } else if (const auto* fd = std::get_if<FuncDeclStmt>(&stmt->node)) {
                if (!fd->type_params.empty()) continue;
                if (has_effect(fd->effects, "decides") || has_effect(fd->effects, "transacts")) {
                    decides_funcs_.insert(fd->name);
                }
                if (has_effect(fd->effects, "suspends")) {
                    suspends_funcs_.insert(fd->name);
                }
            }
        }

        emit_preamble();
        if (!options_.host_prelude.empty()) {
            out_ += options_.host_prelude;
            out_ += "\n";
        }

        // Pass 2: Enums
        for (const auto& stmt : program.statements) {
            if (const auto* ed = std::get_if<EnumDeclStmt>(&stmt->node)) {
                emit_enum(*ed);
            }
        }

        // Pass 3: Forward declarations for interfaces, classes, structs
        for (const auto& stmt : program.statements) {
            if (const auto* id = std::get_if<InterfaceDeclStmt>(&stmt->node)) {
                out_ += std::format("struct {}_Obj;\nusing {} = nox_rt::Ptr<{}_Obj>;\n", id->name, id->name, id->name);
            } else if (const auto* td = std::get_if<TypeDeclStmt>(&stmt->node)) {
                if (!td->type_params.empty()) continue;
                if (td->kind == TypeDeclKind::Struct) {
                    out_ += std::format("struct {};\ninline std::string nox_to_string(const {}&);\ninline std::string nox_to_json(const {}&);\ninline bool nox_from_json(nox_rt::JsonReader&, {}&);\n", td->name, td->name, td->name, td->name);
                } else {
                    out_ += std::format("struct {}_Obj;\nusing {} = nox_rt::Ptr<{}_Obj>;\ninline std::string nox_to_string(const {}&);\ninline std::string nox_to_json(const {}&);\ninline bool nox_from_json(nox_rt::JsonReader&, {}&);\n", td->name, td->name, td->name, td->name, td->name, td->name);
                }
            }
        }
        out_ += "\n";

        // Pass 3.5: Interface definitions (virtual base classes)
        for (const auto& stmt : program.statements) {
            if (const auto* id = std::get_if<InterfaceDeclStmt>(&stmt->node)) {
                emit_interface_decl(*id);
            }
        }

        // Pass 4: Type definitions (non-monomorphized first so generic value fields see complete types)
        for (int pass = 0; pass < 2; ++pass) {
            for (const auto& stmt : program.statements) {
                if (const auto* td = std::get_if<TypeDeclStmt>(&stmt->node)) {
                    if (!td->type_params.empty()) continue;
                    const bool is_mono = td->name.find("__") != std::string::npos;
                    if ((pass == 0) == is_mono) continue;
                    emit_type_decl(*td);
                }
            }
        }

        // Pass 5: Forward declarations for top-level functions (static for aggressive inlining)
        bool has_nox_main = false;
        for (const auto& stmt : program.statements) {
            if (const auto* fd = std::get_if<FuncDeclStmt>(&stmt->node)) {
                if (!fd->type_params.empty()) continue;
                if (fd->name == "main") has_nox_main = true;
                out_ += "static ";
                emit_func_signature(*fd, /*is_method=*/false, /*is_struct_method=*/false, /*emit_defaults=*/true);
                out_ += ";\n";
            }
        }
        out_ += "\n";

        // Pass 6: Top-level globals (variables declared outside functions; emitted before method & function bodies)
        for (const auto& stmt : program.statements) {
            if (const auto* vd = std::get_if<VarDeclStmt>(&stmt->node)) {
                emit_var_decl(*vd, 0);
            }
        }
        out_ += "\n";

        // Pass 6.5: Out-of-line method bodies (all types, top-level function prototypes, and globals are now visible)
        for (const auto& stmt : program.statements) {
            if (const auto* td = std::get_if<TypeDeclStmt>(&stmt->node)) {
                if (!td->type_params.empty()) continue;
                emit_type_methods(*td);
            }
        }

        // Pass 7: Function bodies
        for (const auto& stmt : program.statements) {
            if (const auto* fd = std::get_if<FuncDeclStmt>(&stmt->node)) {
                if (!fd->type_params.empty()) continue;
                emit_line_directive(stmt->span);
                out_ += "static ";
                emit_func_def(*fd, false, false, 0);
                out_ += "\n";
            }
        }

        // Pass 8: Native C++ entry point or loadable C-ABI DLL module
        if (options_.emit_dll_module) {
            emit_dll_exports(program);
        } else {
            out_ += "int main() {\n";
            for (const auto& stmt : program.statements) {
                if (std::holds_alternative<FuncDeclStmt>(stmt->node) ||
                    std::holds_alternative<TypeDeclStmt>(stmt->node) ||
                    std::holds_alternative<InterfaceDeclStmt>(stmt->node) ||
                    std::holds_alternative<EnumDeclStmt>(stmt->node) ||
                    std::holds_alternative<ImportStmt>(stmt->node) ||
                    std::holds_alternative<VarDeclStmt>(stmt->node)) {
                    continue;
                }
                emit_stmt(*stmt, 1);
            }
            if (has_nox_main) {
                if (suspends_funcs_.contains("main")) {
                    out_ += "    nox_rt::spawn_task(nox_fn_main());\n";
                } else {
                    out_ += "    nox_fn_main();\n";
                }
            }
            out_ += "    nox_rt::g_sched.run_until_idle();\n";
            out_ += "    return 0;\n}\n";
        }

        if (diag_.has_errors()) {
            return std::unexpected("C++23 native codegen failed");
        }
        return out_;
    }

private:
    std::string indent(int depth) const {
        return std::string(static_cast<std::size_t>(depth) * 4, ' ');
    }

    std::string mangle_fn(const std::string& name) const {
        return (name == "main") ? "nox_fn_main" : name;
    }

    std::string map_type_name(const std::string& name) const {
        if (!name.empty() && name.back() == '?') {
            return "std::optional<" + map_type_name(name.substr(0, name.size() - 1)) + ">";
        }
        if (name == "int") return "std::int64_t";
        if (name == "float") return "double";
        if (name == "bool") return "bool";
        if (name == "string") return "std::string";
        if (name == "void" || name.empty()) return "void";
        if (name.size() > 2 && name.front() == '[' && name.back() == ']') {
            return "nox_rt::List<" + map_type_name(name.substr(1, name.size() - 2)) + ">";
        }
        if (name.size() > 6 && name.starts_with("Weak<") && name.back() == '>') {
            return "nox_rt::Weak<" + name.substr(5, name.size() - 6) + "_Obj>";
        }
        return name;
    }

    std::string map_type_expr(const TypeExpr& te) const {
        std::string base;
        if (te.is_func) {
            std::string ret = te.func_return_type ? map_type_expr(*te.func_return_type) : "void";
            std::string ps;
            for (std::size_t i = 0; i < te.param_types.size(); ++i) {
                if (i > 0) ps += ", ";
                ps += map_type_expr(te.param_types[i]);
            }
            base = std::format("std::function<{}({})>", ret, ps);
        } else if (te.is_list) {
            base = "nox_rt::List<" + map_type_name(te.element_type) + ">";
        } else if (te.is_weak) {
            base = "nox_rt::Weak<" + te.element_type + "_Obj>";
        } else if (te.is_map) {
            base = "nox_rt::Map<" + map_type_name(te.key_type) + ", " + map_type_name(te.element_type) + ">";
        } else {
            base = map_type_name(te.name);
        }
        return te.optional ? ("std::optional<" + base + ">") : base;
    }

    void emit_preamble() {
        out_ += R"CPP(// Generated by NoxLang Native C++23 Backend
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <coroutine>
#include <cstdint>
#include <format>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace nox_rt {

struct WeakBlock {
    std::uint32_t weak_rc = 1;
    bool alive = true;
};

struct RefCounted {
    mutable std::uint32_t _rc = 0;
    mutable WeakBlock* _wb = nullptr;

    WeakBlock* _get_wb() const {
        if (!_wb) [[unlikely]] {
            _wb = new WeakBlock{};
        }
        return _wb;
    }
    virtual ~RefCounted() {
        if (_wb) [[unlikely]] {
            _wb->alive = false;
            if (--_wb->weak_rc == 0) delete _wb;
        }
    }
};

/// Fast thread-local per-type object pool (zero-overhead EBO mixin, ~2 ns alloc/free).
template <typename T>
struct PoolAlloc {
    struct Node { Node* next; };
    struct Cache {
        Node* head = nullptr;
        std::size_t count = 0;
        ~Cache() {
            while (head) {
                Node* n = head->next;
                ::operator delete(head);
                head = n;
            }
        }
    };
    static inline Cache cache_;
    static void* operator new(std::size_t sz) {
        if (sz == sizeof(T) && cache_.head) [[likely]] {
            Node* n = cache_.head;
            cache_.head = n->next;
            --cache_.count;
            return n;
        }
        return ::operator new(sz);
    }
    static void operator delete(void* ptr, std::size_t sz) noexcept {
        if (!ptr) return;
        if (sz == sizeof(T) && cache_.count < 8192) [[likely]] {
            auto* n = static_cast<Node*>(ptr);
            n->next = cache_.head;
            cache_.head = n;
            ++cache_.count;
            return;
        }
        ::operator delete(ptr);
    }
};

/// Fast 8-byte non-atomic intrusive smart pointer (eliminates std::shared_ptr atomic lock overhead).
template <typename T>
struct Ptr {
    T* p = nullptr;

    Ptr() noexcept = default;
    explicit Ptr(T* raw) noexcept : p(raw) { if (p) ++p->_rc; }
    Ptr(const Ptr& o) noexcept : p(o.p) { if (p) ++p->_rc; }
    Ptr(Ptr&& o) noexcept : p(o.p) { o.p = nullptr; }

    template <typename U, typename = std::enable_if_t<std::is_convertible_v<U*, T*>>>
    Ptr(const Ptr<U>& o) noexcept : p(o.p) { if (p) ++p->_rc; }

    template <typename U, typename = std::enable_if_t<std::is_convertible_v<U*, T*>>>
    Ptr(Ptr<U>&& o) noexcept : p(o.p) { o.p = nullptr; }

    ~Ptr() noexcept {
        if (p && --p->_rc == 0) delete p;
    }

    Ptr& operator=(const Ptr& o) noexcept {
        if (p != o.p) {
            if (o.p) ++o.p->_rc;
            if (p && --p->_rc == 0) delete p;
            p = o.p;
        }
        return *this;
    }
    Ptr& operator=(Ptr&& o) noexcept {
        if (this != &o) {
            if (p && --p->_rc == 0) delete p;
            p = o.p;
            o.p = nullptr;
        }
        return *this;
    }

    T* operator->() const noexcept { return p; }
    T& operator*() const noexcept { return *p; }
    explicit operator bool() const noexcept { return p != nullptr; }
    bool operator==(const Ptr& o) const noexcept { return p == o.p; }
};

template <typename T, typename... Args>
inline Ptr<T> make_ptr(Args&&... args) {
    return Ptr<T>(new T(std::forward<Args>(args)...));
}

struct TxManager {
    int depth = 0;
    std::vector<std::function<void()>> undos;
    void rollback_to(std::size_t mark) {
        while (undos.size() > mark) {
            auto fn = std::move(undos.back());
            undos.pop_back();
            fn();
        }
    }
};
inline TxManager g_tx;

struct TxGuard {
    std::size_t mark;
    bool committed = false;
    TxGuard() : mark(g_tx.undos.size()) { ++g_tx.depth; }
    void commit() noexcept { committed = true; }
    ~TxGuard() {
        if (!committed) g_tx.rollback_to(mark);
        --g_tx.depth;
        if (g_tx.depth == 0) g_tx.undos.clear();
    }
};

template <typename T, typename U>
inline T& tx_set(T& lhs, U&& rhs) {
    if (g_tx.depth > 0) [[unlikely]] {
        auto old = lhs;
        T* ptr = &lhs;
        g_tx.undos.push_back([ptr, old = std::move(old)]() { *ptr = old; });
    }
    lhs = std::forward<U>(rhs);
    return lhs;
}
template <typename T, typename U>
inline T& tx_add_eq(T& lhs, U&& rhs) { return tx_set(lhs, lhs + std::forward<U>(rhs)); }
template <typename T, typename U>
inline T& tx_sub_eq(T& lhs, U&& rhs) { return tx_set(lhs, lhs - std::forward<U>(rhs)); }
template <typename T, typename U>
inline T& tx_mul_eq(T& lhs, U&& rhs) { return tx_set(lhs, lhs * std::forward<U>(rhs)); }
template <typename T, typename U>
inline T& tx_div_eq(T& lhs, U&& rhs) { return tx_set(lhs, lhs / std::forward<U>(rhs)); }

template <typename T>
struct ListBox final : RefCounted {
    std::vector<T> vec;
    ListBox() = default;
    ListBox(std::initializer_list<T> init) : vec(init) {}
};

template <typename T>
struct ListBoxPool {
    std::vector<ListBox<T>*> free_list;
    ~ListBoxPool() {
        for (auto* b : free_list) delete b;
    }
    ListBox<T>* acquire() {
        if (!free_list.empty()) [[likely]] {
            auto* b = free_list.back();
            free_list.pop_back();
            b->_rc = 1;
            return b;
        }
        auto* b = new ListBox<T>();
        b->_rc = 1;
        return b;
    }
    void release(ListBox<T>* b) noexcept {
        if (!b) return;
        if (--b->_rc == 0) {
            b->vec.clear();
            if (free_list.size() < 256 && !b->_wb) [[likely]] {
                free_list.push_back(b);
            } else {
                delete b;
            }
        }
    }
};

template <typename T>
inline ListBoxPool<T> g_list_pool;

template <typename T>
struct List {
    ListBox<T>* data = nullptr;

    List() : data(g_list_pool<T>.acquire()) {}
    List(std::initializer_list<T> init) : data(g_list_pool<T>.acquire()) {
        data->vec.assign(init);
    }
    List(const List& o) noexcept : data(o.data) { if (data) ++data->_rc; }
    List(List&& o) noexcept : data(o.data) { o.data = nullptr; }
    ~List() noexcept { g_list_pool<T>.release(data); }
    List& operator=(const List& o) noexcept {
        if (data != o.data) {
            if (o.data) ++o.data->_rc;
            g_list_pool<T>.release(data);
            data = o.data;
        }
        return *this;
    }
    List& operator=(List&& o) noexcept {
        if (this != &o) {
            g_list_pool<T>.release(data);
            data = o.data;
            o.data = nullptr;
        }
        return *this;
    }

    decltype(auto) operator[](std::int64_t idx) const { return data->vec[static_cast<std::size_t>(idx)]; }

    void push(T val) const {
        if (g_tx.depth > 0) [[unlikely]] {
            List keep = *this;
            g_tx.undos.push_back([keep]() { if (!keep.data->vec.empty()) keep.data->vec.pop_back(); });
        }
        data->vec.push_back(std::move(val));
    }
    T pop() const {
        if (g_tx.depth > 0) [[unlikely]] {
            List keep = *this;
            auto snap = keep.data->vec;
            g_tx.undos.push_back([keep, snap = std::move(snap)]() { keep.data->vec = snap; });
        }
        T val = std::move(data->vec.back());
        data->vec.pop_back();
        return val;
    }
    std::int64_t len() const { return static_cast<std::int64_t>(data->vec.size()); }
    bool is_empty() const { return data->vec.empty(); }
    void clear() const {
        if (g_tx.depth > 0) [[unlikely]] {
            List keep = *this;
            auto snap = keep.data->vec;
            g_tx.undos.push_back([keep, snap = std::move(snap)]() { keep.data->vec = snap; });
        }
        data->vec.clear();
    }
    T remove_at(std::int64_t idx) const {
        if (g_tx.depth > 0) [[unlikely]] {
            List keep = *this;
            auto snap = keep.data->vec;
            g_tx.undos.push_back([keep, snap = std::move(snap)]() { keep.data->vec = snap; });
        }
        auto it = data->vec.begin() + static_cast<std::ptrdiff_t>(idx);
        T val = std::move(*it);
        data->vec.erase(it);
        return val;
    }
    bool contains(const T& val) const {
        return std::find(data->vec.begin(), data->vec.end(), val) != data->vec.end();
    }

    auto begin() { return data->vec.begin(); }
    auto end() { return data->vec.end(); }
    auto begin() const { return data->vec.begin(); }
    auto end() const { return data->vec.end(); }
    bool operator==(const List& o) const { return data->vec == o.data->vec; }
};

template <typename K, typename V>
struct MapBox final : RefCounted, PoolAlloc<MapBox<K, V>> {
    std::unordered_map<K, V> map;
};

template <typename K, typename V>
struct Map {
    Ptr<MapBox<K, V>> entries = make_ptr<MapBox<K, V>>();

    Map() = default;
    Map(std::initializer_list<std::pair<K, V>> init) : entries(make_ptr<MapBox<K, V>>()) {
        entries->map.reserve(init.size());
        for (const auto& [k, v] : init) {
            entries->map[k] = v;
        }
    }

    std::optional<V> get(const K& key) const {
        if (auto it = entries->map.find(key); it != entries->map.end()) {
            return it->second;
        }
        return std::nullopt;
    }
    void set(K key, V val) const {
        if (g_tx.depth > 0) [[unlikely]] {
            auto box = entries;
            auto it = box->map.find(key);
            if (it != box->map.end()) {
                g_tx.undos.push_back([box, key, old = it->second]() { box->map[key] = old; });
            } else {
                g_tx.undos.push_back([box, key]() { box->map.erase(key); });
            }
        }
        entries->map[std::move(key)] = std::move(val);
    }
    V& operator[](const K& key) const {
        if (g_tx.depth > 0) [[unlikely]] {
            auto box = entries;
            auto it = box->map.find(key);
            if (it != box->map.end()) {
                g_tx.undos.push_back([box, key, old = it->second]() { box->map[key] = old; });
            } else {
                g_tx.undos.push_back([box, key]() { box->map.erase(key); });
            }
        }
        return entries->map[key];
    }
    bool has(const K& key) const {
        return entries->map.contains(key);
    }
    bool remove(const K& key) const {
        if (g_tx.depth > 0) [[unlikely]] {
            auto box = entries;
            if (auto it = box->map.find(key); it != box->map.end()) {
                g_tx.undos.push_back([box, key, old = it->second]() { box->map[key] = old; });
            }
        }
        return entries->map.erase(key) > 0;
    }
    std::int64_t len() const { return static_cast<std::int64_t>(entries->map.size()); }
    bool is_empty() const { return entries->map.empty(); }
    void clear() const {
        if (g_tx.depth > 0) [[unlikely]] {
            auto box = entries;
            auto snap = box->map;
            g_tx.undos.push_back([box, snap = std::move(snap)]() { box->map = snap; });
        }
        entries->map.clear();
    }
    List<K> keys() const {
        List<K> out;
        out.data->vec.reserve(entries->map.size());
        for (const auto& [k, _] : entries->map) out.data->vec.push_back(k);
        return out;
    }
    List<V> values() const {
        List<V> out;
        out.data->vec.reserve(entries->map.size());
        for (const auto& [_, v] : entries->map) out.data->vec.push_back(v);
        return out;
    }
};

inline std::string nox_to_string(std::nullopt_t) { return "none"; }
inline std::string nox_to_string(std::int64_t v) { return std::to_string(v); }
inline std::string nox_to_string(int v) { return std::to_string(v); }
inline std::string nox_to_string(double v) { return std::format("{:g}", v); }
inline std::string nox_to_string(bool v) { return v ? "true" : "false"; }
inline std::string nox_to_string(const std::string& v) { return v; }
inline std::string nox_to_string(const char* v) { return std::string(v); }

template <typename T> struct is_std_optional : std::false_type {};
template <typename T> struct is_std_optional<std::optional<T>> : std::true_type {};

template <typename T>
std::string to_str(const T& v) {
    if constexpr (is_std_optional<std::decay_t<T>>::value) {
        return v.has_value() ? to_str(*v) : std::string("none");
    } else {
        using nox_rt::nox_to_string;
        return nox_to_string(v);
    }
}

template <typename A, typename B>
struct unify_type { using type = std::common_type_t<A, B>; };
template <typename A>
struct unify_type<A, std::nullopt_t> { using type = std::optional<A>; };
template <typename B>
struct unify_type<std::nullopt_t, B> { using type = std::optional<B>; };
template <>
struct unify_type<std::nullopt_t, std::nullopt_t> { using type = std::nullopt_t; };
template <typename T>
struct unify_type<std::optional<T>, std::nullopt_t> { using type = std::optional<T>; };
template <typename T>
struct unify_type<std::nullopt_t, std::optional<T>> { using type = std::optional<T>; };
template <typename A, typename B>
struct unify_type<std::optional<A>, B> { using type = std::optional<typename unify_type<A, B>::type>; };
template <typename A, typename B>
struct unify_type<A, std::optional<B>> { using type = std::optional<typename unify_type<A, B>::type>; };
template <typename A, typename B>
struct unify_type<std::optional<A>, std::optional<B>> { using type = std::optional<typename unify_type<A, B>::type>; };

template <typename ThenFn, typename ElseFn>
inline auto cond_eval(bool c, ThenFn&& t, ElseFn&& e) {
    using A = std::decay_t<decltype(t())>;
    using B = std::decay_t<decltype(e())>;
    if constexpr (std::is_void_v<A> || std::is_void_v<B>) {
        if (c) t(); else e();
    } else {
        using R = typename unify_type<A, B>::type;
        if (c) return static_cast<R>(t());
        return static_cast<R>(e());
    }
}

template <typename Opt, typename ThenFn, typename ElseFn>
inline auto if_let_eval(Opt&& opt, ThenFn&& t, ElseFn&& e) {
    if constexpr (std::is_same_v<std::decay_t<Opt>, std::nullopt_t>) {
        return e();
    } else {
        using A = std::decay_t<decltype(t(*opt))>;
        using B = std::decay_t<decltype(e())>;
        if constexpr (std::is_void_v<A> || std::is_void_v<B>) {
            if (opt.has_value()) t(*opt); else e();
        } else {
            using R = typename unify_type<A, B>::type;
            if (opt.has_value()) return static_cast<R>(t(*opt));
            return static_cast<R>(e());
        }
    }
}

template <typename Opt, typename Getter>
inline auto safe_member(const Opt& opt, Getter&& getter) {
    if constexpr (std::is_same_v<std::decay_t<Opt>, std::nullopt_t>) {
        return std::nullopt;
    } else {
        using Raw = std::decay_t<decltype(getter(*opt))>;
        if constexpr (is_std_optional<Raw>::value) {
            if (opt.has_value()) return getter(*opt);
            return Raw{std::nullopt};
        } else {
            if (opt.has_value()) return std::optional<Raw>{getter(*opt)};
            return std::optional<Raw>{std::nullopt};
        }
    }
}

template <typename Opt, typename FallbackFn>
inline auto coalesce(Opt&& opt, FallbackFn&& fallback) {
    if constexpr (std::is_same_v<std::decay_t<Opt>, std::nullopt_t>) {
        return fallback();
    } else {
        using LhsT = typename std::decay_t<Opt>::value_type;
        using RhsT = std::decay_t<decltype(fallback())>;
        using R = typename unify_type<LhsT, RhsT>::type;
        if (opt.has_value()) return static_cast<R>(*opt);
        return static_cast<R>(fallback());
    }
}

template <typename T>
std::string nox_to_string(const List<T>& lst) {
    std::string s = "[";
    for (std::size_t i = 0; i < lst.data->vec.size(); ++i) {
        if (i > 0) s += ", ";
        s += to_str(lst.data->vec[i]);
    }
    s += "]";
    return s;
}

template <typename K, typename V>
std::string nox_to_string(const Map<K, V>& m) {
    std::string s = "map { ";
    std::size_t idx = 0;
    for (const auto& [k, v] : m.entries->map) {
        if (idx++ > 0) s += ", ";
        s += to_str(k) + " => " + to_str(v);
    }
    s += " }";
    return s;
}

template <typename... Args>
void print(const Args&... args) {
    std::size_t i = 0;
    ((std::cout << (i++ > 0 ? " " : "") << to_str(args)), ...);
    std::cout << '\n';
}

template <typename T>
std::string str(const T& v) { return to_str(v); }

template <typename T>
struct Weak {
    T* raw = nullptr;
    WeakBlock* wb = nullptr;

    Weak() noexcept = default;
    explicit Weak(const Ptr<T>& strong) : raw(strong.p), wb(strong.p ? strong.p->_get_wb() : nullptr) {
        if (wb) ++wb->weak_rc;
    }
    Weak(const Weak& o) noexcept : raw(o.raw), wb(o.wb) {
        if (wb) ++wb->weak_rc;
    }
    Weak(Weak&& o) noexcept : raw(o.raw), wb(o.wb) {
        o.raw = nullptr;
        o.wb = nullptr;
    }
    ~Weak() noexcept {
        if (wb && --wb->weak_rc == 0) delete wb;
    }
    Weak& operator=(const Weak& o) noexcept {
        if (this != &o) {
            if (o.wb) ++o.wb->weak_rc;
            if (wb && --wb->weak_rc == 0) delete wb;
            raw = o.raw;
            wb = o.wb;
        }
        return *this;
    }
    Weak& operator=(Weak&& o) noexcept {
        if (this != &o) {
            if (wb && --wb->weak_rc == 0) delete wb;
            raw = o.raw;
            wb = o.wb;
            o.raw = nullptr;
            o.wb = nullptr;
        }
        return *this;
    }

    bool is_alive() const noexcept {
        return raw != nullptr && wb != nullptr && wb->alive;
    }
    std::optional<Ptr<T>> get() const {
        if (is_alive()) return Ptr<T>(raw);
        return std::nullopt;
    }
    bool operator==(const Weak& o) const noexcept {
        return (is_alive() ? raw : nullptr) == (o.is_alive() ? o.raw : nullptr);
    }
};

template <typename T>
inline Weak<T> make_weak(const Ptr<T>& strong) {
    return Weak<T>(strong);
}

template <typename T>
inline std::string nox_to_string(const Weak<T>& w) {
    return w.is_alive() ? "<weak>" : "<weak (expired)>";
}

inline std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) out += std::format("\\u{:04x}", static_cast<unsigned>(c));
                else out.push_back(static_cast<char>(c));
                break;
        }
    }
    out.push_back('"');
    return out;
}

inline std::string nox_to_json(std::nullopt_t) { return "null"; }
inline std::string nox_to_json(std::int64_t v) { return std::to_string(v); }
inline std::string nox_to_json(int v) { return std::to_string(v); }
inline std::string nox_to_json(double v) { return std::format("{:g}", v); }
inline std::string nox_to_json(bool v) { return v ? "true" : "false"; }
inline std::string nox_to_json(const std::string& v) { return json_escape(v); }
inline std::string nox_to_json(const char* v) { return json_escape(v); }
template <typename T>
inline std::string nox_to_json(const Weak<T>&) { return "null"; }
template <typename Sig>
inline std::string nox_to_json(const std::function<Sig>&) { return "null"; }
template <typename T>
inline std::string nox_to_json(const Ptr<T>&) { return "null"; }

template <typename T>
std::string to_json(const T& v);

template <typename T>
inline std::string nox_to_json(const List<T>& lst) {
    std::string out = "[";
    for (std::size_t i = 0; i < lst.data->vec.size(); ++i) {
        if (i > 0) out += ",";
        out += to_json(lst.data->vec[i]);
    }
    out += "]";
    return out;
}

template <typename K, typename V>
inline std::string nox_to_json(const Map<K, V>& m) {
    std::vector<std::pair<std::string, const V*>> items;
    items.reserve(m.entries->map.size());
    for (const auto& [k, v] : m.entries->map) {
        items.emplace_back(to_str(k), &v);
    }
    std::sort(items.begin(), items.end(),
        [](const auto& a, const auto& b) { return a.first < b.first; });
    std::string out = "{";
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out += ",";
        out += json_escape(items[i].first) + ":" + to_json(*items[i].second);
    }
    out += "}";
    return out;
}

template <typename T>
std::string to_json(const T& v) {
    if constexpr (is_std_optional<std::decay_t<T>>::value) {
        return v.has_value() ? to_json(*v) : std::string("null");
    } else if constexpr (std::is_enum_v<std::decay_t<T>>) {
        return json_escape(to_str(v));
    } else {
        using nox_rt::nox_to_json;
        return nox_to_json(v);
    }
}

inline std::int64_t len(const std::string& s) { return static_cast<std::int64_t>(s.size()); }
template <typename T>
std::int64_t len(const List<T>& lst) { return lst.len(); }
template <typename K, typename V>
std::int64_t len(const Map<K, V>& m) { return m.len(); }

template <typename T>
std::int64_t to_int(T v) { return static_cast<std::int64_t>(v); }
template <typename T>
double to_float(T v) { return static_cast<double>(v); }
template <typename T>
T abs_val(T v) { return std::abs(v); }
template <typename A, typename B>
auto min_val(A a, B b) { using R = std::common_type_t<A, B>; return std::min(static_cast<R>(a), static_cast<R>(b)); }
template <typename A, typename B>
auto max_val(A a, B b) { using R = std::common_type_t<A, B>; return std::max(static_cast<R>(a), static_cast<R>(b)); }
template <typename T> double sqrt_val(T v) { return std::sqrt(static_cast<double>(v)); }
template <typename T> double sin_val(T v) { return std::sin(static_cast<double>(v)); }
template <typename T> double cos_val(T v) { return std::cos(static_cast<double>(v)); }
template <typename T> double tan_val(T v) { return std::tan(static_cast<double>(v)); }
template <typename T> double floor_val(T v) { return std::floor(static_cast<double>(v)); }
template <typename T> double ceil_val(T v) { return std::ceil(static_cast<double>(v)); }
template <typename T> double round_val(T v) { return std::round(static_cast<double>(v)); }
template <typename A, typename B> double pow_val(A a, B b) { return std::pow(static_cast<double>(a), static_cast<double>(b)); }
template <typename A, typename B, typename C>
auto clamp_val(A v, B lo, C hi) {
    using R = std::common_type_t<A, B, C>;
    return std::clamp(static_cast<R>(v), static_cast<R>(lo), static_cast<R>(hi));
}
template <typename A, typename B, typename C>
double lerp_val(A a, B b, C t) {
    return static_cast<double>(a) + (static_cast<double>(b) - static_cast<double>(a)) * static_cast<double>(t);
}
inline double clock_ms() {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration<double, std::milli>(now).count();
}
template <typename T> double asin_val(T v) { return std::asin(static_cast<double>(v)); }
template <typename T> double acos_val(T v) { return std::acos(static_cast<double>(v)); }
template <typename A, typename B> double atan2_val(A y, B x) { return std::atan2(static_cast<double>(y), static_cast<double>(x)); }
template <typename T> T sign_val(T v) { return v > T{0} ? T{1} : (v < T{0} ? T{-1} : T{0}); }
template <typename A, typename B, typename C>
double move_toward_val(A cur, B target, C max_delta) {
    const double c = static_cast<double>(cur);
    const double t = static_cast<double>(target);
    const double d = static_cast<double>(max_delta);
    const double diff = t - c;
    return (std::abs(diff) <= d) ? t : (c + (diff > 0.0 ? d : -d));
}
template <typename A, typename B, typename C>
double smoothstep_val(A e0, B e1, C x) {
    const double a = static_cast<double>(e0);
    const double b = static_cast<double>(e1);
    const double v = static_cast<double>(x);
    if (b == a) return v < a ? 0.0 : 1.0;
    const double t = std::clamp((v - a) / (b - a), 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}
template <typename T> double deg_to_rad_val(T deg) { return static_cast<double>(deg) * (3.14159265358979323846 / 180.0); }
template <typename T> double rad_to_deg_val(T rad) { return static_cast<double>(rad) * (180.0 / 3.14159265358979323846); }
inline std::mt19937_64& rng_engine() {
    static std::mt19937_64 rng{std::random_device{}()};
    return rng;
}
inline void seed_rand_val(std::int64_t seed) {
    rng_engine().seed(static_cast<std::uint64_t>(seed));
}
inline double rand_float_val() {
    return std::uniform_real_distribution<double>(0.0, 1.0)(rng_engine());
}
inline std::int64_t rand_int_val(std::int64_t lo, std::int64_t hi) {
    if (lo > hi) std::swap(lo, hi);
    return std::uniform_int_distribution<std::int64_t>(lo, hi)(rng_engine());
}

template <typename T>
inline std::string fmt_val(const T& v, std::string_view spec) {
    if (spec.empty()) return to_str(v);
    if constexpr (std::is_arithmetic_v<std::decay_t<T>> && !std::is_same_v<std::decay_t<T>, bool>) {
        if (spec.front() == '.') {
            std::string_view digits = spec.substr(1);
            if (!digits.empty() && (digits.back() == 'f' || digits.back() == 'F')) digits.remove_suffix(1);
            int prec = 0;
            bool ok = !digits.empty();
            for (char c : digits) {
                if (!std::isdigit(static_cast<unsigned char>(c))) { ok = false; break; }
                prec = prec * 10 + (c - '0');
            }
            if (ok) return std::format("{:.{}f}", static_cast<double>(v), prec);
        }
        if constexpr (std::is_integral_v<std::decay_t<T>>) {
            if (spec == "x") return std::format("{:x}", static_cast<std::uint64_t>(v));
            if (spec == "X") return std::format("{:X}", static_cast<std::uint64_t>(v));
            if (spec.size() >= 2 && spec.front() == '0') {
                int w = 0;
                bool ok = true;
                for (std::size_t i = 1; i < spec.size(); ++i) {
                    if (!std::isdigit(static_cast<unsigned char>(spec[i]))) { ok = false; break; }
                    w = w * 10 + (spec[i] - '0');
                }
                if (ok) return std::format("{:0{}}", static_cast<std::int64_t>(v), w);
            }
        }
    }
    if (spec.size() >= 2 && (spec.front() == '>' || spec.front() == '<')) {
        int w = 0;
        bool ok = true;
        for (std::size_t i = 1; i < spec.size(); ++i) {
            if (!std::isdigit(static_cast<unsigned char>(spec[i]))) { ok = false; break; }
            w = w * 10 + (spec[i] - '0');
        }
        if (ok) {
            std::string s = to_str(v);
            if (static_cast<int>(s.size()) >= w) return s;
            const std::size_t pad = static_cast<std::size_t>(w) - s.size();
            return (spec.front() == '>') ? (std::string(pad, ' ') + s) : (s + std::string(pad, ' '));
        }
    }
    return to_str(v);
}

struct JsonReader {
    std::string_view s;
    std::size_t pos = 0;

    void ws() noexcept {
        while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n')) ++pos;
    }
    bool consume(char c) noexcept {
        ws();
        if (pos < s.size() && s[pos] == c) { ++pos; return true; }
        return false;
    }
    bool consume_lit(std::string_view lit) noexcept {
        ws();
        if (s.substr(pos, lit.size()) == lit) { pos += lit.size(); return true; }
        return false;
    }
    bool read_string(std::string& out) {
        ws();
        if (pos >= s.size() || s[pos] != '"') return false;
        ++pos;
        out.clear();
        while (pos < s.size() && s[pos] != '"') {
            if (s[pos] == '\\') {
                ++pos;
                if (pos >= s.size()) return false;
                switch (s[pos++]) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    default: return false;
                }
            } else {
                out.push_back(s[pos++]);
            }
        }
        if (pos >= s.size() || s[pos] != '"') return false;
        ++pos;
        return true;
    }
    bool read_int(std::int64_t& out) {
        ws();
        const std::size_t start = pos;
        if (pos < s.size() && s[pos] == '-') ++pos;
        if (pos >= s.size() || !std::isdigit(static_cast<unsigned char>(s[pos]))) return false;
        while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
        if (pos < s.size() && (s[pos] == '.' || s[pos] == 'e' || s[pos] == 'E')) return false;
        try {
            out = std::stoll(std::string(s.substr(start, pos - start)));
            return true;
        } catch (...) { return false; }
    }
    bool read_double(double& out) {
        ws();
        const std::size_t start = pos;
        if (pos < s.size() && s[pos] == '-') ++pos;
        if (pos >= s.size() || !std::isdigit(static_cast<unsigned char>(s[pos]))) return false;
        while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
        if (pos < s.size() && s[pos] == '.') {
            ++pos;
            if (pos >= s.size() || !std::isdigit(static_cast<unsigned char>(s[pos]))) return false;
            while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
        }
        if (pos < s.size() && (s[pos] == 'e' || s[pos] == 'E')) {
            ++pos;
            if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) ++pos;
            if (pos >= s.size() || !std::isdigit(static_cast<unsigned char>(s[pos]))) return false;
            while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
        }
        try {
            out = std::stod(std::string(s.substr(start, pos - start)));
            return true;
        } catch (...) { return false; }
    }
    bool skip_value() {
        ws();
        if (pos >= s.size()) return false;
        if (s[pos] == '"') { std::string tmp; return read_string(tmp); }
        if (s[pos] == '{') {
            ++pos;
            if (consume('}')) return true;
            std::string k;
            do { if (!read_string(k) || !consume(':') || !skip_value()) return false; } while (consume(','));
            return consume('}');
        }
        if (s[pos] == '[') {
            ++pos;
            if (consume(']')) return true;
            do { if (!skip_value()) return false; } while (consume(','));
            return consume(']');
        }
        if (consume_lit("true") || consume_lit("false") || consume_lit("null")) return true;
        double d = 0.0;
        return read_double(d);
    }
};

inline bool nox_from_json(JsonReader& r, std::int64_t& out) { return r.read_int(out); }
inline bool nox_from_json(JsonReader& r, double& out) { return r.read_double(out); }
inline bool nox_from_json(JsonReader& r, bool& out) {
    if (r.consume_lit("true")) { out = true; return true; }
    if (r.consume_lit("false")) { out = false; return true; }
    return false;
}
inline bool nox_from_json(JsonReader& r, std::string& out) { return r.read_string(out); }
template <typename T>
inline bool nox_from_json(JsonReader&, Weak<T>&) { return false; }
template <typename Sig>
inline bool nox_from_json(JsonReader&, std::function<Sig>&) { return false; }
template <typename T>
inline bool nox_from_json(JsonReader&, Ptr<T>&) { return false; }

template <typename T>
inline bool parse_json_into(JsonReader& r, T& out);

template <typename T>
inline bool nox_from_json(JsonReader& r, std::optional<T>& out) {
    if (r.consume_lit("null")) { out = std::nullopt; return true; }
    T val{};
    if (!parse_json_into(r, val)) return false;
    out = std::move(val);
    return true;
}

template <typename T>
inline bool nox_from_json(JsonReader& r, List<T>& out) {
    if (!r.consume('[')) return false;
    List<T> lst;
    if (!r.consume(']')) {
        do {
            T elem{};
            if (!parse_json_into(r, elem)) return false;
            lst.data->vec.push_back(std::move(elem));
        } while (r.consume(','));
        if (!r.consume(']')) return false;
    }
    out = std::move(lst);
    return true;
}

template <typename V>
inline bool nox_from_json(JsonReader& r, Map<std::string, V>& out) {
    if (!r.consume('{')) return false;
    Map<std::string, V> m;
    if (!r.consume('}')) {
        do {
            std::string k;
            V v{};
            if (!r.read_string(k) || !r.consume(':') || !parse_json_into(r, v)) return false;
            m.entries->map[std::move(k)] = std::move(v);
        } while (r.consume(','));
        if (!r.consume('}')) return false;
    }
    out = std::move(m);
    return true;
}

template <typename K, typename V>
inline bool nox_from_json(JsonReader&, Map<K, V>&) { return false; }

template <typename T>
inline bool parse_json_into(JsonReader& r, T& out) {
    using nox_rt::nox_from_json;
    return nox_from_json(r, out);
}

template <typename T>
inline std::optional<T> from_json(const std::string& text) {
    JsonReader r{text, 0};
    T out{};
    if (!parse_json_into(r, out)) return std::nullopt;
    r.ws();
    if (r.pos != r.s.size()) return std::nullopt;
    return out;
}

inline std::int64_t str_len(const std::string& s) { return static_cast<std::int64_t>(s.size()); }
inline bool str_is_empty(const std::string& s) { return s.empty(); }
inline bool str_contains(const std::string& s, const std::string& sub) { return s.find(sub) != std::string::npos; }
inline bool str_starts_with(const std::string& s, const std::string& pre) { return s.starts_with(pre); }
inline bool str_ends_with(const std::string& s, const std::string& suf) { return s.ends_with(suf); }
inline std::string str_trim(const std::string& s) {
    std::size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    std::size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}
inline std::string str_to_upper(const std::string& s) {
    std::string out = s;
    for (char& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return out;
}
inline std::string str_to_lower(const std::string& s) {
    std::string out = s;
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}
inline std::string str_replace(const std::string& s, const std::string& from, const std::string& to) {
    if (from.empty()) return s;
    std::string out;
    std::size_t pos = 0;
    while (true) {
        const std::size_t f = s.find(from, pos);
        if (f == std::string::npos) { out.append(s, pos, s.size() - pos); break; }
        out.append(s, pos, f - pos);
        out.append(to);
        pos = f + from.size();
    }
    return out;
}
inline List<std::string> str_split(const std::string& s, const std::string& sep) {
    List<std::string> out;
    if (sep.empty()) {
        for (char c : s) out.push(std::string(1, c));
        return out;
    }
    std::size_t pos = 0;
    while (true) {
        const std::size_t f = s.find(sep, pos);
        if (f == std::string::npos) { out.push(s.substr(pos)); break; }
        out.push(s.substr(pos, f - pos));
        pos = f + sep.size();
    }
    return out;
}

template <typename Fn>
struct DeferGuard {
    Fn fn;
    ~DeferGuard() { fn(); }
};
template <typename Fn>
DeferGuard<Fn> make_defer(Fn&& fn) { return DeferGuard<Fn>{std::forward<Fn>(fn)}; }

template <typename... Args>
struct Signal {
    std::vector<std::function<void(Args...)>> listeners;
    using PayloadT = std::conditional_t<sizeof...(Args) == 0, int, std::tuple_element_t<0, std::tuple<Args..., int>>>;
    struct Waiter {
        std::coroutine_handle<> h;
        std::shared_ptr<bool> alive;
        PayloadT* dst = nullptr;
    };
    std::vector<Waiter> waiters;

    void connect(std::function<void(Args...)> cb) {
        listeners.push_back(std::move(cb));
    }
    void emit(Args... args) {
        auto snapshot = listeners;
        for (auto& cb : snapshot) {
            cb(args...);
        }
        auto ws = std::move(waiters);
        waiters.clear();
        for (auto& w : ws) {
            if (w.alive && *w.alive && w.h && !w.h.done()) {
                if constexpr (sizeof...(Args) > 0) {
                    if (w.dst) *w.dst = std::get<0>(std::tuple<Args...>(args...));
                }
                w.h.resume();
            }
        }
    }
    auto await_next() {
        struct Awaiter {
            Signal* sig;
            std::shared_ptr<bool> alive = std::make_shared<bool>(true);
            PayloadT value{};
            ~Awaiter() { if (alive) *alive = false; }
            bool await_ready() const noexcept { return false; }
            void await_suspend(std::coroutine_handle<> h) {
                sig->waiters.push_back(Waiter{h, alive, &value});
            }
            auto await_resume() {
                if constexpr (sizeof...(Args) == 0) { return; }
                else { return value; }
            }
        };
        return Awaiter{this};
    }
};

struct CoroScheduler {
    struct TimerEntry {
        double wake_time = 0.0;
        std::coroutine_handle<> h;
        std::shared_ptr<bool> alive;
    };
    struct RootTask {
        std::coroutine_handle<> h;
        std::function<void()> destroy_fn;
    };
    double now = 0.0;
    std::vector<TimerEntry> timers;
    std::vector<std::coroutine_handle<>> ready;
    std::vector<RootTask> roots;

    void schedule_ready(std::coroutine_handle<> h) {
        if (h && !h.done()) ready.push_back(h);
    }
    void schedule_timer(double seconds, std::coroutine_handle<> h, std::shared_ptr<bool> alive) {
        timers.push_back(TimerEntry{now + std::max(0.0, seconds), h, std::move(alive)});
    }
    void tick(double dt) {
        now += std::max(0.0, dt);
        while (!ready.empty()) {
            auto batch = std::move(ready);
            ready.clear();
            for (auto h : batch) {
                if (h && !h.done()) h.resume();
            }
        }
        std::erase_if(timers, [](const TimerEntry& t) {
            return !t.alive || !*t.alive || !t.h || t.h.done();
        });
        std::vector<TimerEntry> due;
        std::erase_if(timers, [&](TimerEntry& t) {
            if (t.wake_time <= now + 1e-12) {
                due.push_back(std::move(t));
                return true;
            }
            return false;
        });
        for (auto& d : due) {
            if (d.alive && *d.alive && d.h && !d.h.done()) d.h.resume();
        }
        while (!ready.empty()) {
            auto batch = std::move(ready);
            ready.clear();
            for (auto h : batch) {
                if (h && !h.done()) h.resume();
            }
        }
        std::erase_if(roots, [](const RootTask& r) { return !r.h || r.h.done(); });
    }
    void clear() {
        ready.clear();
        timers.clear();
        for (auto& r : roots) {
            if (r.destroy_fn) r.destroy_fn();
        }
        roots.clear();
        now = 0.0;
    }
    void run_until_idle() {
        while (true) {
            while (!ready.empty()) {
                auto batch = std::move(ready);
                ready.clear();
                for (auto h : batch) {
                    if (h && !h.done()) h.resume();
                }
            }
            std::erase_if(timers, [](const TimerEntry& t) {
                return !t.alive || !*t.alive || !t.h || t.h.done();
            });
            if (timers.empty()) break;
            auto it = std::min_element(timers.begin(), timers.end(),
                [](const TimerEntry& a, const TimerEntry& b) { return a.wake_time < b.wake_time; });
            now = std::max(now, it->wake_time);
            std::vector<TimerEntry> due;
            std::erase_if(timers, [&](TimerEntry& t) {
                if (t.wake_time <= now + 1e-12) {
                    due.push_back(std::move(t));
                    return true;
                }
                return false;
            });
            for (auto& d : due) {
                if (d.alive && *d.alive && d.h && !d.h.done()) d.h.resume();
            }
        }
        for (auto& r : roots) {
            if (r.destroy_fn) r.destroy_fn();
        }
        roots.clear();
    }
};
inline CoroScheduler g_sched;

template <typename T = void>
struct Task;

template <>
struct Task<void> {
    struct promise_type {
        std::function<void()> on_done;
        std::coroutine_handle<> continuation;
        promise_type() = default;
        Task get_return_object() { return Task{std::coroutine_handle<promise_type>::from_promise(*this)}; }
        std::suspend_always initial_suspend() noexcept { return {}; }
        struct FinalAwaiter {
            bool await_ready() noexcept { return false; }
            std::coroutine_handle<> await_suspend(std::coroutine_handle<promise_type> h) noexcept {
                auto cb = std::move(h.promise().on_done);
                auto cont = h.promise().continuation;
                if (cb) cb();
                return cont ? cont : std::noop_coroutine();
            }
            void await_resume() noexcept {}
        };
        FinalAwaiter final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() { std::rethrow_exception(std::current_exception()); }
    };
    std::coroutine_handle<promise_type> h;
    explicit Task(std::coroutine_handle<promise_type> handle = {}) noexcept : h(handle) {}
    Task(Task&& o) noexcept : h(o.h) { o.h = {}; }
    Task& operator=(Task&& o) noexcept {
        if (this != &o) { if (h) h.destroy(); h = o.h; o.h = {}; }
        return *this;
    }
    Task(const Task&) = delete;
    Task& operator=(const Task&) = delete;
    ~Task() { if (h) h.destroy(); }

    bool await_ready() const noexcept { return !h || h.done(); }
    std::coroutine_handle<> await_suspend(std::coroutine_handle<> caller) noexcept {
        h.promise().continuation = caller;
        return h;
    }
    void await_resume() noexcept {}
};

template <typename T>
struct Task {
    struct promise_type {
        std::optional<T> value;
        std::coroutine_handle<> continuation;
        promise_type() = default;
        Task get_return_object() { return Task{std::coroutine_handle<promise_type>::from_promise(*this)}; }
        std::suspend_always initial_suspend() noexcept { return {}; }
        struct FinalAwaiter {
            bool await_ready() noexcept { return false; }
            std::coroutine_handle<> await_suspend(std::coroutine_handle<promise_type> h) noexcept {
                return h.promise().continuation ? h.promise().continuation : std::noop_coroutine();
            }
            void await_resume() noexcept {}
        };
        FinalAwaiter final_suspend() noexcept { return {}; }
        void return_value(T v) { value = std::move(v); }
        void unhandled_exception() { std::rethrow_exception(std::current_exception()); }
    };
    std::coroutine_handle<promise_type> h;
    explicit Task(std::coroutine_handle<promise_type> handle = {}) noexcept : h(handle) {}
    Task(Task&& o) noexcept : h(o.h) { o.h = {}; }
    Task& operator=(Task&& o) noexcept {
        if (this != &o) { if (h) h.destroy(); h = o.h; o.h = {}; }
        return *this;
    }
    Task(const Task&) = delete;
    Task& operator=(const Task&) = delete;
    ~Task() { if (h) h.destroy(); }

    bool await_ready() const noexcept { return !h || h.done(); }
    std::coroutine_handle<> await_suspend(std::coroutine_handle<> caller) noexcept {
        h.promise().continuation = caller;
        return h;
    }
    T await_resume() { return std::move(*h.promise().value); }
};

inline auto sleep_coro(double seconds) {
    struct SleepAwaiter {
        double secs;
        std::shared_ptr<bool> alive = std::make_shared<bool>(true);
        ~SleepAwaiter() { if (alive) *alive = false; }
        bool await_ready() const noexcept { return secs <= 0.0; }
        void await_suspend(std::coroutine_handle<> h) {
            g_sched.schedule_timer(secs, h, alive);
        }
        void await_resume() noexcept {}
    };
    return SleepAwaiter{seconds};
}

inline void spawn_task(Task<void> t) {
    auto holder = std::make_shared<Task<void>>(std::move(t));
    auto raw = holder->h;
    g_sched.roots.push_back(CoroScheduler::RootTask{raw, [holder]() mutable { holder.reset(); }});
    if (raw && !raw.done()) raw.resume();
}

template <typename Fn>
inline Task<void> run_coro(Fn fn) {
    co_await fn();
}

struct BranchScope {
    std::vector<std::shared_ptr<Task<void>>> children;
    void add(Task<void> t) {
        auto holder = std::make_shared<Task<void>>(std::move(t));
        auto raw = holder->h;
        children.push_back(holder);
        if (raw && !raw.done()) raw.resume();
    }
    ~BranchScope() {
        for (auto& c : children) c.reset();
        children.clear();
    }
};

inline auto join_tasks(int mode, std::vector<Task<void>> tasks, BranchScope* scope = nullptr) {
    struct JoinAwaiter {
        int mode; // 0 = race, 1 = sync, 2 = rush
        std::vector<std::shared_ptr<Task<void>>> tasks;
        BranchScope* scope;
        bool resumed = false;
        std::size_t remaining = 0;
        std::coroutine_handle<> parent;

        bool await_ready() const noexcept { return tasks.empty(); }
        void await_suspend(std::coroutine_handle<> caller) {
            parent = caller;
            remaining = tasks.size();
            for (std::size_t i = 0; i < tasks.size(); ++i) {
                auto& t = tasks[i];
                t->h.promise().on_done = [this, i]() {
                    if (resumed) return;
                    if (mode == 0) {
                        resumed = true;
                        for (std::size_t j = 0; j < tasks.size(); ++j) {
                            if (j != i) tasks[j].reset();
                        }
                        g_sched.schedule_ready(parent);
                    } else if (mode == 2) {
                        resumed = true;
                        for (std::size_t j = 0; j < tasks.size(); ++j) {
                            if (j != i && tasks[j] && tasks[j]->h && !tasks[j]->h.done()) {
                                auto keep = tasks[j];
                                if (scope) scope->children.push_back(keep);
                                else g_sched.roots.push_back(CoroScheduler::RootTask{keep->h, [keep]() mutable { keep.reset(); }});
                            }
                        }
                        g_sched.schedule_ready(parent);
                    } else {
                        if (--remaining == 0) {
                            resumed = true;
                            g_sched.schedule_ready(parent);
                        }
                    }
                };
            }
            for (auto& t : tasks) {
                if (resumed) break;
                if (t && t->h && !t->h.done()) t->h.resume();
            }
        }
        void await_resume() noexcept {
            if (mode != 2) tasks.clear();
        }
    };
    std::vector<std::shared_ptr<Task<void>>> wrapped;
    wrapped.reserve(tasks.size());
    for (auto& t : tasks) wrapped.push_back(std::make_shared<Task<void>>(std::move(t)));
    return JoinAwaiter{mode, std::move(wrapped), scope, false, 0, {}};
}

} // namespace nox_rt

)CPP";
    }

    void emit_enum(const EnumDeclStmt& ed) {
        if (ed.variant_payloads.empty()) {
            out_ += std::format("enum class {} {{\n", ed.name);
            for (const auto& v : ed.variants) {
                out_ += std::format("    {},\n", v);
            }
            out_ += "};\n";
            out_ += std::format("inline std::string nox_to_string({} v) {{\n    switch (v) {{\n", ed.name);
            for (const auto& v : ed.variants) {
                out_ += std::format("        case {}::{}: return \"{}::{}\";\n", ed.name, v, ed.name, v);
            }
            out_ += "    }\n    return \"<enum>\";\n}\n";
            out_ += std::format("inline bool nox_from_json(nox_rt::JsonReader& r, {}& out) {{\n    std::string s;\n    if (!r.read_string(s)) return false;\n", ed.name);
            for (const auto& v : ed.variants) {
                out_ += std::format("    if (s == \"{}::{}\" || s == \"{}\") {{ out = {}::{}; return true; }}\n", ed.name, v, v, ed.name, v);
            }
            out_ += "    return false;\n}\n\n";
            return;
        }

        // Tagged-union enum backed by std::variant
        out_ += std::format("struct {} {{\n", ed.name);
        for (const auto& v : ed.variants) {
            out_ += std::format("    struct {}_V {{\n", v);
            if (auto pit = ed.variant_payloads.find(v); pit != ed.variant_payloads.end()) {
                for (std::size_t i = 0; i < pit->second.size(); ++i) {
                    out_ += std::format("        {} _{};\n", map_type_expr(pit->second[i]), i);
                }
            }
            out_ += std::format("        bool operator==(const {}_V&) const = default;\n    }};\n", v);
        }
        out_ += "    std::variant<";
        for (std::size_t i = 0; i < ed.variants.size(); ++i) {
            if (i > 0) out_ += ", ";
            out_ += ed.variants[i] + "_V";
        }
        out_ += "> _v;\n";
        for (const auto& v : ed.variants) {
            auto pit = ed.variant_payloads.find(v);
            if (pit == ed.variant_payloads.end() || pit->second.empty()) {
                out_ += std::format("    static {} {}() {{ return {}{{{}_V{{}}}}; }}\n", ed.name, v, ed.name, v);
            } else {
                out_ += std::format("    static {} {}(", ed.name, v);
                for (std::size_t i = 0; i < pit->second.size(); ++i) {
                    if (i > 0) out_ += ", ";
                    out_ += std::format("{} _{}", map_type_expr(pit->second[i]), i);
                }
                out_ += std::format(") {{ return {}{{{}_V{{", ed.name, v);
                for (std::size_t i = 0; i < pit->second.size(); ++i) {
                    if (i > 0) out_ += ", ";
                    out_ += std::format("std::move(_{})", i);
                }
                out_ += "}};\n    }\n";
            }
        }
        out_ += std::format("    bool operator==(const {}&) const = default;\n}};\n", ed.name);

        out_ += std::format("inline std::string nox_to_string(const {}& e) {{\n", ed.name);
        for (std::size_t vi = 0; vi < ed.variants.size(); ++vi) {
            const auto& v = ed.variants[vi];
            out_ += std::format("    {} (const auto* _p = std::get_if<{}::{}_V>(&e._v)) {{\n", vi == 0 ? "if" : "else if", ed.name, v);
            auto pit = ed.variant_payloads.find(v);
            if (pit == ed.variant_payloads.end() || pit->second.empty()) {
                out_ += std::format("        (void)_p; return \"{}::{}\";\n", ed.name, v);
            } else {
                out_ += std::format("        return std::string(\"{}::{}(\")", ed.name, v);
                for (std::size_t i = 0; i < pit->second.size(); ++i) {
                    if (i > 0) out_ += " + \", \"";
                    out_ += std::format(" + nox_rt::to_str(_p->_{})", i);
                }
                out_ += " + \")\";\n";
            }
            out_ += "    }\n";
        }
        out_ += "    return \"<enum>\";\n}\n";
        out_ += std::format("inline std::string nox_to_json(const {}& e) {{ return nox_rt::json_escape(nox_to_string(e)); }}\n", ed.name);
        out_ += std::format("inline bool nox_from_json(nox_rt::JsonReader&, {}&) {{ return false; }}\n\n", ed.name);
    }

    std::string map_param_type(const TypeExpr& te) const {
        std::string t = map_type_expr(te);
        if (te.is_func || te.is_list || te.is_map || te.name == "string" || class_types_.contains(te.name)) {
            return "const " + t + "&";
        }
        return t;
    }

    void emit_interface_decl(const InterfaceDeclStmt& id) {
        const char* inherit = uses_multi_iface_ ? "virtual public nox_rt::RefCounted" : "public nox_rt::RefCounted";
        out_ += std::format("struct {}_Obj : {} {{\n", id.name, inherit);
        out_ += std::format("    virtual ~{}_Obj() = default;\n", id.name);
        for (const auto& m : id.methods) {
            const bool decides = has_effect(m.effects, "decides");
            std::string ret = m.return_type ? map_type_expr(*m.return_type) : "void";
            if (decides) ret = (ret == "void") ? "bool" : std::format("std::optional<{}>", ret);
            out_ += std::format("    virtual {} {}(", ret, m.name);
            for (std::size_t i = 0; i < m.params.size(); ++i) {
                if (i > 0) out_ += ", ";
                std::string pt = m.params[i].type ? map_param_type(*m.params[i].type) : "auto";
                out_ += std::format("{} {}", pt, m.params[i].name);
            }
            out_ += ") = 0;\n";
        }
        out_ += "};\n\n";
    }

    void emit_type_decl(const TypeDeclStmt& td) {
        const bool is_struct = (td.kind == TypeDeclKind::Struct);
        const std::string cpp_name = is_struct ? td.name : (td.name + "_Obj");

        out_ += std::format("struct {}", cpp_name);
        if (!is_struct) {
            out_ += " final : ";
            if (!td.interfaces.empty()) {
                for (std::size_t i = 0; i < td.interfaces.size(); ++i) {
                    if (i > 0) out_ += ", ";
                    out_ += std::format("public {}_Obj", td.interfaces[i]);
                }
                out_ += std::format(", public nox_rt::PoolAlloc<{}>", cpp_name);
            } else {
                out_ += std::format("public nox_rt::RefCounted, public nox_rt::PoolAlloc<{}>", cpp_name);
            }
        }
        out_ += " {\n";
        for (const auto& f : td.fields) {
            out_ += std::format("    {} {}", map_type_expr(f.type), f.name);
            if (f.default_value) {
                out_ += " = " + emit_expr(*f.default_value);
            } else {
                out_ += "{}";
            }
            out_ += ";\n";
        }
        for (const auto& sig : td.signals) {
            std::string stypes;
            for (std::size_t i = 0; i < sig.params.size(); ++i) {
                if (i > 0) stypes += ", ";
                stypes += sig.params[i].type ? map_type_expr(*sig.params[i].type) : "std::int64_t";
            }
            out_ += std::format("    nox_rt::Signal<{}> {};\n", stypes, sig.name);
        }
        out_ += "\n";

        // Default constructor (when positional constructor has required params) so types can be nested inside generics
        std::size_t required_fields = 0;
        for (std::size_t i = 0; i < td.fields.size(); ++i) {
            if (!td.fields[i].default_value) required_fields = i + 1;
        }
        if (required_fields > 0) {
            out_ += std::format("    {}() = default;\n", cpp_name);
        }

        // Positional constructor supporting omitted trailing default fields
        out_ += std::format("    {}(", cpp_name);
        for (std::size_t i = 0; i < td.fields.size(); ++i) {
            if (i > 0) out_ += ", ";
            out_ += std::format("{} _{}", map_type_expr(td.fields[i].type), td.fields[i].name);
            if (i >= required_fields && td.fields[i].default_value) {
                out_ += " = " + emit_expr(*td.fields[i].default_value);
            }
        }
        out_ += ")";
        if (!td.fields.empty()) {
            out_ += " : ";
            for (std::size_t i = 0; i < td.fields.size(); ++i) {
                if (i > 0) out_ += ", ";
                out_ += std::format("{}(std::move(_{}))", td.fields[i].name, td.fields[i].name);
            }
        }
        out_ += " {}\n\n";

        if (is_struct) {
            out_ += std::format("    bool operator==(const {}&) const = default;\n\n", cpp_name);
        }

        // Method declarations (bodies emitted out-of-line in Pass 4.5 once all types are complete)
        for (const auto& m : td.methods) {
            out_ += "    ";
            emit_func_signature(m, /*is_method=*/true, /*is_struct_method=*/is_struct, /*emit_defaults=*/true);
            out_ += ";\n";
            if (is_struct && m.params.size() == 1 && m.params[0].type) {
                const char* compound_sym = nullptr;
                const char* bin_sym = nullptr;
                if (m.name == "__op_add") { compound_sym = "+="; bin_sym = "+"; }
                else if (m.name == "__op_sub") { compound_sym = "-="; bin_sym = "-"; }
                else if (m.name == "__op_mul") { compound_sym = "*="; bin_sym = "*"; }
                else if (m.name == "__op_div") { compound_sym = "/="; bin_sym = "/"; }
                if (compound_sym) {
                    const std::string pt = map_param_type(*m.params[0].type);
                    out_ += std::format(
                        "    {}& operator{}({} _rhs) {{ *this = (*this) {} _rhs; return *this; }}\n",
                        cpp_name, compound_sym, pt, bin_sym
                    );
                }
            }
        }

        out_ += "};\n";

        if (!is_struct) {
            // Factory helper for `Hero(...)` -> `nox_rt::make_ptr<Hero_Obj>(...)`
            out_ += std::format("template <typename... Args>\ninline {} {}_make(Args&&... args) {{\n", td.name, td.name);
            out_ += std::format("    return nox_rt::make_ptr<{}_Obj>(std::forward<Args>(args)...);\n}}\n", td.name);
        }

        // Pretty `nox_to_string` & `nox_to_json` formatters
        if (is_struct) {
            out_ += std::format("inline std::string nox_to_string(const {}& v) {{\n", td.name);
            out_ += std::format("    return std::string(\"{}(\")", td.name);
            for (std::size_t i = 0; i < td.fields.size(); ++i) {
                if (i > 0) out_ += " + \", \"";
                out_ += std::format(" + \"{}: \" + nox_rt::to_str(v.{})", td.fields[i].name, td.fields[i].name);
            }
            out_ += " + \")\";\n}\n";
            out_ += std::format("inline std::string nox_to_json(const {}& v) {{\n", td.name);
            out_ += "    return std::string(\"{\")";
            for (std::size_t i = 0; i < td.fields.size(); ++i) {
                if (i > 0) out_ += " + \",\"";
                out_ += std::format(" + \"\\\"{}\\\":\" + nox_rt::to_json(v.{})", td.fields[i].name, td.fields[i].name);
            }
            out_ += " + \"}\";\n}\n";
            out_ += std::format("inline bool nox_from_json(nox_rt::JsonReader& r, {}& out) {{\n", td.name);
            out_ += "    if (!r.consume('{')) return false;\n";
            out_ += std::format("    {} tmp{{}};\n", td.name);
            for (std::size_t i = 0; i < td.fields.size(); ++i) {
                out_ += std::format("    bool _seen_{} = {};\n", i, td.fields[i].default_value ? "true" : "false");
            }
            out_ += "    if (!r.consume('}')) {\n        do {\n            std::string _k;\n            if (!r.read_string(_k) || !r.consume(':')) return false;\n";
            for (std::size_t i = 0; i < td.fields.size(); ++i) {
                out_ += std::format("            {} (_k == \"{}\") {{ if (!nox_rt::parse_json_into(r, tmp.{})) return false; _seen_{} = true; }}\n",
                    i == 0 ? "if" : "else if", td.fields[i].name, td.fields[i].name, i);
            }
            out_ += td.fields.empty()
                ? "            if (!r.skip_value()) return false;\n"
                : "            else { if (!r.skip_value()) return false; }\n";
            out_ += "        } while (r.consume(','));\n        if (!r.consume('}')) return false;\n    }\n";
            for (std::size_t i = 0; i < td.fields.size(); ++i) {
                out_ += std::format("    if (!_seen_{}) return false;\n", i);
            }
            out_ += "    out = std::move(tmp);\n    return true;\n}\n\n";
        } else {
            out_ += std::format("inline std::string nox_to_string(const {}& v) {{\n", td.name);
            out_ += std::format("    return std::string(\"{} {{ \")", td.name);
            for (std::size_t i = 0; i < td.fields.size(); ++i) {
                if (i > 0) out_ += " + \", \"";
                out_ += std::format(" + \"{}: \" + nox_rt::to_str(v->{})", td.fields[i].name, td.fields[i].name);
            }
            out_ += " + \" }\";\n}\n";
            out_ += std::format("inline std::string nox_to_json(const {}& v) {{\n", td.name);
            out_ += "    if (!v.p) return \"null\";\n";
            out_ += "    return std::string(\"{\")";
            for (std::size_t i = 0; i < td.fields.size(); ++i) {
                if (i > 0) out_ += " + \",\"";
                out_ += std::format(" + \"\\\"{}\\\":\" + nox_rt::to_json(v->{})", td.fields[i].name, td.fields[i].name);
            }
            out_ += " + \"}\";\n}\n";
            out_ += std::format("inline bool nox_from_json(nox_rt::JsonReader& r, {}& out) {{\n", td.name);
            out_ += "    if (!r.consume('{')) return false;\n";
            out_ += std::format("    auto tmp = nox_rt::make_ptr<{}_Obj>();\n", td.name);
            for (std::size_t i = 0; i < td.fields.size(); ++i) {
                out_ += std::format("    bool _seen_{} = {};\n", i, td.fields[i].default_value ? "true" : "false");
            }
            out_ += "    if (!r.consume('}')) {\n        do {\n            std::string _k;\n            if (!r.read_string(_k) || !r.consume(':')) return false;\n";
            for (std::size_t i = 0; i < td.fields.size(); ++i) {
                out_ += std::format("            {} (_k == \"{}\") {{ if (!nox_rt::parse_json_into(r, tmp->{})) return false; _seen_{} = true; }}\n",
                    i == 0 ? "if" : "else if", td.fields[i].name, td.fields[i].name, i);
            }
            out_ += td.fields.empty()
                ? "            if (!r.skip_value()) return false;\n"
                : "            else { if (!r.skip_value()) return false; }\n";
            out_ += "        } while (r.consume(','));\n        if (!r.consume('}')) return false;\n    }\n";
            for (std::size_t i = 0; i < td.fields.size(); ++i) {
                out_ += std::format("    if (!_seen_{}) return false;\n", i);
            }
            out_ += "    out = std::move(tmp);\n    return true;\n}\n\n";
        }
    }

    void emit_type_methods(const TypeDeclStmt& td) {
        if (td.methods.empty()) return;
        const bool is_struct = (td.kind == TypeDeclKind::Struct);
        const std::string cpp_name = is_struct ? td.name : (td.name + "_Obj");
        const bool prev_is_class_method = in_class_method_;
        in_class_method_ = !is_struct;
        for (const auto& m : td.methods) {
            out_ += "inline ";
            emit_func_def(m, /*is_method=*/true, /*is_struct_method=*/is_struct, 0, cpp_name + "::");
            out_ += "\n";
        }
        in_class_method_ = prev_is_class_method;
    }

    void emit_func_signature(
        const FuncDeclStmt& fd,
        bool is_method,
        bool is_struct_method,
        bool emit_defaults,
        std::string_view qualifier = {}
    ) {
        const bool decides = has_effect(fd.effects, "decides") || has_effect(fd.effects, "transacts");
        const bool suspends = has_effect(fd.effects, "suspends");
        std::string ret = fd.return_type ? map_type_expr(*fd.return_type) : "void";
        if (decides) {
            ret = (ret == "void") ? "bool" : std::format("std::optional<{}>", ret);
        }
        if (suspends) {
            ret = std::format("nox_rt::Task<{}>", ret);
        }
        std::string fname = is_method ? fd.name : mangle_fn(fd.name);
        if (is_method) {
            if (fd.name == "__op_add") fname = "operator+";
            else if (fd.name == "__op_sub") fname = "operator-";
            else if (fd.name == "__op_mul") fname = "operator*";
            else if (fd.name == "__op_div") fname = "operator/";
            else if (fd.name == "__op_neg") fname = "operator-";
        }
        out_ += std::format("{} {}{}(", ret, qualifier, fname);
        for (std::size_t i = 0; i < fd.params.size(); ++i) {
            if (i > 0) out_ += ", ";
            std::string pt = fd.params[i].type ? map_param_type(*fd.params[i].type) : "auto";
            out_ += std::format("{} {}", pt, fd.params[i].name);
            if (emit_defaults && fd.params[i].default_value) {
                out_ += " = " + emit_expr(*fd.params[i].default_value);
            }
        }
        out_ += ")";
        if (is_struct_method) {
            out_ += " const";
        }
    }

    void emit_func_def(
        const FuncDeclStmt& fd,
        bool is_method,
        bool is_struct_method,
        int depth,
        std::string_view qualifier = {}
    ) {
        const bool prev_decides = in_decides_;
        const bool prev_decides_void = decides_returns_void_;
        const bool prev_transacts = in_transacts_;
        const bool prev_suspends = in_suspends_;
        in_transacts_ = has_effect(fd.effects, "transacts");
        in_decides_ = has_effect(fd.effects, "decides") || in_transacts_;
        in_suspends_ = has_effect(fd.effects, "suspends");
        decides_returns_void_ = in_decides_ && (!fd.return_type || fd.return_type->name == "void");

        out_ += indent(depth);
        emit_func_signature(fd, is_method, is_struct_method, /*emit_defaults=*/false, qualifier);
        out_ += " {\n";

        if (in_suspends_) {
            out_ += indent(depth + 1) + "nox_rt::BranchScope _nox_branches;\n";
            out_ += indent(depth + 1) + "(void)_nox_branches;\n";
        }
        if (in_transacts_) {
            out_ += indent(depth + 1) + "nox_rt::TxGuard _nox_tx;\n";
        }
        if (is_method) {
            if (is_struct_method) {
                out_ += indent(depth + 1) + "const auto& self = *this;\n";
            } else {
                out_ += indent(depth + 1) + "auto* self = this;\n";
            }
        }

        const char* ret_kw = in_suspends_ ? "co_return" : "return";
        for (const auto& stmt : fd.body.statements) {
            emit_stmt(*stmt, depth + 1);
        }
        if (fd.body.tail_expr) {
            emit_line_directive(fd.body.tail_expr->span);
            const bool is_void_fn = !fd.return_type || fd.return_type->name == "void";
            if (is_void_fn && !in_decides_) {
                out_ += indent(depth + 1) + emit_expr(*fd.body.tail_expr) + ";\n";
                if (in_suspends_) out_ += indent(depth + 1) + "co_return;\n";
            } else {
                if (in_transacts_) {
                    out_ += indent(depth + 1) + "auto _nox_tx_res = " + emit_expr(*fd.body.tail_expr) + ";\n";
                    out_ += indent(depth + 1) + "_nox_tx.commit();\n";
                    out_ += indent(depth + 1) + std::string(ret_kw) + " _nox_tx_res;\n";
                } else {
                    out_ += indent(depth + 1) + std::string(ret_kw) + " " + emit_expr(*fd.body.tail_expr) + ";\n";
                }
            }
        } else if (decides_returns_void_) {
            if (in_transacts_) {
                out_ += indent(depth + 1) + "_nox_tx.commit();\n";
            }
            out_ += indent(depth + 1) + std::string(ret_kw) + " true;\n";
        } else if (in_suspends_) {
            out_ += indent(depth + 1) + "co_return;\n";
        }

        out_ += indent(depth) + "}\n";
        in_decides_ = prev_decides;
        decides_returns_void_ = prev_decides_void;
        in_transacts_ = prev_transacts;
        in_suspends_ = prev_suspends;
    }

    void emit_var_decl(const VarDeclStmt& s, int depth) {
        std::string type_str = s.type ? map_type_expr(*s.type) : "auto";
        // Handle `?` unwrapping inside `<decides>` variable initializers
        if (const auto* try_expr = std::get_if<TryExpr>(&s.initializer->node)) {
            const std::string tmp = std::format("_nox_try_{}", temp_id_++);
            const char* fail_ret = decides_returns_void_ ? "false" : "std::nullopt";
            out_ += std::format("{}auto {} = {};\n", indent(depth), tmp, emit_expr(*try_expr->operand));
            out_ += std::format("{}if (!{}) return {};\n", indent(depth), tmp, fail_ret);
            out_ += std::format("{}{} {} = *{};\n", indent(depth), type_str, s.name, tmp);
            return;
        }
        out_ += std::format("{}{} {} = {};\n", indent(depth), type_str, s.name, emit_expr(*s.initializer));
    }

    void emit_stmt(const Stmt& stmt, int depth) {
        if (!std::holds_alternative<ImportStmt>(stmt.node) &&
            !std::holds_alternative<InterfaceDeclStmt>(stmt.node) &&
            !std::holds_alternative<EnumDeclStmt>(stmt.node) &&
            !std::holds_alternative<FuncDeclStmt>(stmt.node) &&
            !std::holds_alternative<TypeDeclStmt>(stmt.node)) {
            emit_line_directive(stmt.span);
        }
        std::visit(
            Overloaded{
                [&](const ImportStmt&) {},
                [&](const InterfaceDeclStmt&) {},
                [&](const EnumDeclStmt&) {},
                [&](const FuncDeclStmt&) {},
                [&](const TypeDeclStmt&) {},
                [&](const VarDeclStmt& s) {
                    emit_var_decl(s, depth);
                },
                [&](const ReturnStmt& s) {
                    const char* ret_kw = in_suspends_ ? "co_return" : "return";
                    if (s.value) {
                        if (in_transacts_) {
                            out_ += std::format("{}auto _nox_tx_r = {}; _nox_tx.commit(); {} _nox_tx_r;\n", indent(depth), emit_expr(*s.value), ret_kw);
                        } else {
                            out_ += std::format("{}{} {};\n", indent(depth), ret_kw, emit_expr(*s.value));
                        }
                    } else if (in_decides_) {
                        if (in_transacts_) out_ += indent(depth) + "_nox_tx.commit();\n";
                        out_ += indent(depth) + std::string(ret_kw) + " true;\n";
                    } else {
                        out_ += indent(depth) + std::string(ret_kw) + ";\n";
                    }
                },
                [&](const WhileStmt& s) {
                    out_ += std::format("{}while ({}) {{\n", indent(depth), emit_expr(*s.condition));
                    emit_block_body(s.body, depth + 1, /*return_tail=*/false);
                    out_ += indent(depth) + "}\n";
                },
                [&](const LoopStmt& s) {
                    out_ += indent(depth) + "while (true) {\n";
                    emit_block_body(s.body, depth + 1, /*return_tail=*/false);
                    out_ += indent(depth) + "}\n";
                },
                [&](const ForStmt& s) {
                    if (const auto* range = std::get_if<RangeExpr>(&s.iterable->node)) {
                        out_ += std::format(
                            "{}for (std::int64_t {} = {}, _nox_end_{} = {}; {} < _nox_end_{}; ++{}) {{\n",
                            indent(depth), s.var_name, emit_expr(*range->start), temp_id_,
                            emit_expr(*range->end), s.var_name, temp_id_, s.var_name
                        );
                        ++temp_id_;
                    } else {
                        out_ += std::format("{}for (const auto& {} : {}) {{\n", indent(depth), s.var_name, emit_expr(*s.iterable));
                    }
                    emit_block_body(s.body, depth + 1, /*return_tail=*/false);
                    out_ += indent(depth) + "}\n";
                },
                [&](const BreakStmt&) {
                    out_ += indent(depth) + "break;\n";
                },
                [&](const ContinueStmt&) {
                    out_ += indent(depth) + "continue;\n";
                },
                [&](const DeferStmt& s) {
                    const std::string dname = std::format("_nox_defer_{}", temp_id_++);
                    out_ += std::format("{}auto {} = nox_rt::make_defer([&]() {{\n", indent(depth), dname);
                    emit_block_body(s.body, depth + 1, /*return_tail=*/false);
                    out_ += indent(depth) + "});\n";
                },
                [&](const ExprStmt& s) {
                    // Verse-style boolean guard statement `(cond)?` inside `<decides>`!
                    if (const auto* te = std::get_if<TryExpr>(&s.expr->node)) {
                        const char* fail_ret = decides_returns_void_ ? "false" : "std::nullopt";
                        out_ += std::format("{}if (!({})) return {};\n", indent(depth), emit_expr(*te->operand), fail_ret);
                        return;
                    }
                    // Statement-position `if (...) { ... }` without IIFE lambda overhead
                    if (const auto* ie = std::get_if<IfExpr>(&s.expr->node)) {
                        out_ += std::format("{}if ({}) {{\n", indent(depth), emit_expr(*ie->condition));
                        emit_block_body(ie->then_branch, depth + 1, false);
                        out_ += indent(depth) + "}";
                        if (ie->else_branch) {
                            out_ += " else {\n";
                            if (const auto* eb = std::get_if<BlockExpr>(&(*ie->else_branch)->node)) {
                                emit_block_body(*eb, depth + 1, false);
                            } else {
                                out_ += indent(depth + 1) + emit_expr(**ie->else_branch) + ";\n";
                            }
                            out_ += indent(depth) + "}";
                        }
                        out_ += "\n";
                        return;
                    }
                    out_ += std::format("{}{};\n", indent(depth), emit_expr(*s.expr));
                },
            },
            stmt.node
        );
    }

    void emit_block_body(const BlockExpr& block, int depth, bool return_tail) {
        for (const auto& s : block.statements) {
            emit_stmt(*s, depth);
        }
        if (block.tail_expr) {
            if (return_tail) {
                out_ += std::format("{}return {};\n", indent(depth), emit_expr(*block.tail_expr));
            } else if (const auto* te = std::get_if<TryExpr>(&block.tail_expr->node)) {
                const char* fail_ret = decides_returns_void_ ? "false" : "std::nullopt";
                const char* ret_kw = in_suspends_ ? "co_return" : "return";
                out_ += std::format("{}if (!({})) {} {};\n", indent(depth), emit_expr(*te->operand), ret_kw, fail_ret);
            } else if (const auto* ie = std::get_if<IfExpr>(&block.tail_expr->node)) {
                out_ += std::format("{}if ({}) {{\n", indent(depth), emit_expr(*ie->condition));
                emit_block_body(ie->then_branch, depth + 1, false);
                out_ += indent(depth) + "}";
                if (ie->else_branch) {
                    out_ += " else {\n";
                    if (const auto* eb = std::get_if<BlockExpr>(&(*ie->else_branch)->node)) {
                        emit_block_body(*eb, depth + 1, false);
                    } else {
                        out_ += indent(depth + 1) + emit_expr(**ie->else_branch) + ";\n";
                    }
                    out_ += indent(depth) + "}";
                }
                out_ += "\n";
            } else {
                out_ += std::format("{}{};\n", indent(depth), emit_expr(*block.tail_expr));
            }
        }
    }

    std::string emit_member_access(const Expr& obj_expr, const std::string& member) {
        const std::string obj = emit_expr(obj_expr);
        // Use a tiny C++23 helper lambda so `.` works seamlessly on BOTH `T` (struct/List) and `std::shared_ptr<T>` / `T*` (class)!
        return std::format(
            "([&](auto&& _o) -> decltype(auto) {{ if constexpr (requires {{ _o->{}; }}) {{ return (_o->{}); }} else {{ return (_o.{}); }} }})({})",
            member, member, member, obj
        );
    }

    std::string emit_expr(const Expr& expr) {
        return std::visit(
            Overloaded{
                [&](const IntLiteralExpr& e) -> std::string {
                    return std::format("std::int64_t{{{}}}", e.value);
                },
                [&](const FloatLiteralExpr& e) -> std::string {
                    std::string s = std::format("{:g}", e.value);
                    if (s.find('.') == std::string::npos && s.find('e') == std::string::npos && s.find('E') == std::string::npos) {
                        s += ".0";
                    }
                    return s;
                },
                [&](const BoolLiteralExpr& e) -> std::string {
                    return e.value ? "true" : "false";
                },
                [&](const NoneLiteralExpr&) -> std::string {
                    return "std::nullopt";
                },
                [&](const StringLiteralExpr& e) -> std::string {
                    return std::format("std::string({})", escape_cpp_string(e.value));
                },
                [&](const InterpolatedStringExpr& e) -> std::string {
                    if (e.parts.empty()) return "std::string(\"\")";
                    std::string acc;
                    for (std::size_t i = 0; i < e.parts.size(); ++i) {
                        if (i > 0) acc += " + ";
                        const bool has_fmt = (i < e.formats.size() && !e.formats[i].empty());
                        if (has_fmt) {
                            acc += std::format("nox_rt::fmt_val({}, {})", emit_expr(*e.parts[i]), escape_cpp_string(e.formats[i]));
                        } else if (std::holds_alternative<StringLiteralExpr>(e.parts[i]->node)) {
                            acc += emit_expr(*e.parts[i]);
                        } else {
                            acc += std::format("nox_rt::str({})", emit_expr(*e.parts[i]));
                        }
                    }
                    return "(" + acc + ")";
                },
                [&](const ListLiteralExpr& e) -> std::string {
                    if (e.elements.empty()) {
                        return "{}";
                    }
                    std::string elems;
                    for (std::size_t i = 0; i < e.elements.size(); ++i) {
                        if (i > 0) elems += ", ";
                        elems += emit_expr(*e.elements[i]);
                    }
                    return std::format("nox_rt::List{{{}}}", elems);
                },
                [&](const MapLiteralExpr& e) -> std::string {
                    if (e.entries.empty()) {
                        return "{}";
                    }
                    std::string pairs;
                    for (std::size_t i = 0; i < e.entries.size(); ++i) {
                        if (i > 0) pairs += ", ";
                        pairs += std::format("std::pair{{{}, {}}}", emit_expr(*e.entries[i].first), emit_expr(*e.entries[i].second));
                    }
                    return std::format("nox_rt::Map{{{}}}", pairs);
                },
                [&](const RangeExpr&) -> std::string {
                    return "0";
                },
                [&](const IdentifierExpr& e) -> std::string {
                    return e.name;
                },
                [&](const SelfExpr&) -> std::string {
                    return "self";
                },
                [&](const MemberExpr& e) -> std::string {
                    return emit_member_access(*e.object, e.member);
                },
                [&](const SafeMemberExpr& e) -> std::string {
                    return std::format(
                        "nox_rt::safe_member({}, [&](auto&& _o) -> decltype(auto) {{ if constexpr (requires {{ _o->{}; }}) {{ return (_o->{}); }} else {{ return (_o.{}); }} }})",
                        emit_expr(*e.object), e.member, e.member, e.member
                    );
                },
                [&](const CoalesceExpr& e) -> std::string {
                    return std::format(
                        "nox_rt::coalesce({}, [&]() {{ return {}; }})",
                        emit_expr(*e.left), emit_expr(*e.right)
                    );
                },
                [&](const IndexExpr& e) -> std::string {
                    return std::format("({})[{}]", emit_expr(*e.object), emit_expr(*e.index));
                },
                [&](const EnumVariantExpr& e) -> std::string {
                    if (tagged_enum_types_.contains(e.enum_name)) {
                        return std::format("{}::{}()", e.enum_name, e.variant_name);
                    }
                    return std::format("{}::{}", e.enum_name, e.variant_name);
                },
                [&](const UnaryExpr& e) -> std::string {
                    const char* op = (e.op == TokenKind::Minus) ? "-" : "!";
                    return std::format("({}({}))", op, emit_expr(*e.operand));
                },
                [&](const TryExpr& e) -> std::string {
                    return emit_expr(*e.operand);
                },
                [&](const BinaryExpr& e) -> std::string {
                    if ((e.op == TokenKind::EqualEqual || e.op == TokenKind::BangEqual) &&
                        std::holds_alternative<NoneLiteralExpr>(e.left->node) &&
                        std::holds_alternative<NoneLiteralExpr>(e.right->node)) {
                        return e.op == TokenKind::EqualEqual ? "true" : "false";
                    }
                    const char* op = "+";
                    switch (e.op) {
                        case TokenKind::Plus: op = "+"; break;
                        case TokenKind::Minus: op = "-"; break;
                        case TokenKind::Star: op = "*"; break;
                        case TokenKind::Slash: op = "/"; break;
                        case TokenKind::Percent: op = "%"; break;
                        case TokenKind::EqualEqual: op = "=="; break;
                        case TokenKind::BangEqual: op = "!="; break;
                        case TokenKind::Less: op = "<"; break;
                        case TokenKind::LessEqual: op = "<="; break;
                        case TokenKind::Greater: op = ">"; break;
                        case TokenKind::GreaterEqual: op = ">="; break;
                        case TokenKind::AmpAmp: op = "&&"; break;
                        case TokenKind::PipePipe: op = "||"; break;
                        default: break;
                    }
                    return std::format("({} {} {})", emit_expr(*e.left), op, emit_expr(*e.right));
                },
                [&](const AssignExpr& e) -> std::string {
                    if (in_transacts_) {
                        const char* fn = "tx_set";
                        switch (e.op) {
                            case TokenKind::Equal: fn = "tx_set"; break;
                            case TokenKind::PlusEqual: fn = "tx_add_eq"; break;
                            case TokenKind::MinusEqual: fn = "tx_sub_eq"; break;
                            case TokenKind::StarEqual: fn = "tx_mul_eq"; break;
                            case TokenKind::SlashEqual: fn = "tx_div_eq"; break;
                            default: break;
                        }
                        return std::format("nox_rt::{}({}, {})", fn, emit_expr(*e.target), emit_expr(*e.value));
                    }
                    const char* op = "=";
                    switch (e.op) {
                        case TokenKind::Equal: op = "="; break;
                        case TokenKind::PlusEqual: op = "+="; break;
                        case TokenKind::MinusEqual: op = "-="; break;
                        case TokenKind::StarEqual: op = "*="; break;
                        case TokenKind::SlashEqual: op = "/="; break;
                        default: break;
                    }
                    return std::format("({} {} {})", emit_expr(*e.target), op, emit_expr(*e.value));
                },
                [&](const CallExpr& e) -> std::string {
                    std::string args;
                    for (std::size_t i = 0; i < e.args.size(); ++i) {
                        if (i > 0) args += ", ";
                        args += emit_expr(*e.args[i]);
                    }

                    if (const auto* ev = std::get_if<EnumVariantExpr>(&e.callee->node)) {
                        return std::format("{}::{}({})", ev->enum_name, ev->variant_name, args);
                    }

                    if (const auto* mem = std::get_if<MemberExpr>(&e.callee->node)) {
                        const std::string obj = emit_expr(*mem->object);
                        const std::string& m = mem->member;
                        if (m == "len" || m == "is_empty" || m == "contains" || m == "starts_with" ||
                            m == "ends_with" || m == "trim" || m == "to_upper" || m == "to_lower" ||
                            m == "replace" || m == "split") {
                            const std::string str_args = args.empty() ? "_o" : ("_o, " + args);
                            return std::format(
                                "([&](auto&& _o) -> decltype(auto) {{ if constexpr (std::is_same_v<std::decay_t<decltype(_o)>, std::string>) {{ return nox_rt::str_{}({}); }} else if constexpr (std::is_pointer_v<std::decay_t<decltype(_o)>> || requires {{ _o.operator->(); }}) {{ return _o->{}({}); }} else {{ return _o.{}({}); }} }})({})",
                                m, str_args, m, args, m, args, obj
                            );
                        }
                        std::string call_str = std::format(
                            "([&](auto&& _o) -> decltype(auto) {{ if constexpr (std::is_pointer_v<std::decay_t<decltype(_o)>> || requires {{ _o.operator->(); }}) {{ return _o->{}({}); }} else {{ return _o.{}({}); }} }})({})",
                            m, args, m, args, obj
                        );
                        if (in_suspends_ && suspends_methods_.contains(m)) {
                            return std::format("(co_await {})", call_str);
                        }
                        return call_str;
                    }

                    if (const auto* ident = std::get_if<IdentifierExpr>(&e.callee->node)) {
                        const std::string& n = ident->name;
                        if (n == "sleep") return std::format("(co_await nox_rt::sleep_coro(static_cast<double>({})))", args);
                        if (n == "print") return std::format("nox_rt::print({})", args);
                        if (n == "str") return std::format("nox_rt::str({})", args);
                        if (n == "to_json") return std::format("nox_rt::to_json({})", args);
                        if (n == "from_json" && !e.type_args.empty()) {
                            return std::format("nox_rt::from_json<{}>({})", map_type_expr(e.type_args[0]), args);
                        }
                        if (n == "seed_rand") return std::format("nox_rt::seed_rand_val({})", args);
                        if (n == "Weak" || n == "weak") return std::format("nox_rt::make_weak({})", args);
                        if (n == "len") return std::format("nox_rt::len({})", args);
                        if (n == "int") return std::format("nox_rt::to_int({})", args);
                        if (n == "float") return std::format("nox_rt::to_float({})", args);
                        if (n == "abs") return std::format("nox_rt::abs_val({})", args);
                        if (n == "min") return std::format("nox_rt::min_val({})", args);
                        if (n == "max") return std::format("nox_rt::max_val({})", args);
                        if (n == "sqrt") return std::format("nox_rt::sqrt_val({})", args);
                        if (n == "sin") return std::format("nox_rt::sin_val({})", args);
                        if (n == "cos") return std::format("nox_rt::cos_val({})", args);
                        if (n == "tan") return std::format("nox_rt::tan_val({})", args);
                        if (n == "asin") return std::format("nox_rt::asin_val({})", args);
                        if (n == "acos") return std::format("nox_rt::acos_val({})", args);
                        if (n == "atan2") return std::format("nox_rt::atan2_val({})", args);
                        if (n == "sign") return std::format("nox_rt::sign_val({})", args);
                        if (n == "move_toward") return std::format("nox_rt::move_toward_val({})", args);
                        if (n == "smoothstep") return std::format("nox_rt::smoothstep_val({})", args);
                        if (n == "deg_to_rad") return std::format("nox_rt::deg_to_rad_val({})", args);
                        if (n == "rad_to_deg") return std::format("nox_rt::rad_to_deg_val({})", args);
                        if (n == "rand_float") return "nox_rt::rand_float_val()";
                        if (n == "rand_int") return std::format("nox_rt::rand_int_val({})", args);
                        if (n == "floor") return std::format("nox_rt::floor_val({})", args);
                        if (n == "ceil") return std::format("nox_rt::ceil_val({})", args);
                        if (n == "round") return std::format("nox_rt::round_val({})", args);
                        if (n == "pow") return std::format("nox_rt::pow_val({})", args);
                        if (n == "clamp") return std::format("nox_rt::clamp_val({})", args);
                        if (n == "lerp") return std::format("nox_rt::lerp_val({})", args);
                        if (n == "clock_ms") return "nox_rt::clock_ms()";
                        if (class_types_.contains(n)) return std::format("{}_make({})", n, args);
                        std::string call_str = std::format("{}({})", mangle_fn(n), args);
                        if (in_suspends_ && suspends_funcs_.contains(n)) {
                            return std::format("(co_await {})", call_str);
                        }
                        return call_str;
                    }
                    return std::format("{}({})", emit_expr(*e.callee), args);
                },
                [&](const BlockExpr& e) -> std::string {
                    std::string saved = std::move(out_);
                    out_.clear();
                    emit_block_body(e, 1, /*return_tail=*/true);
                    std::string body = std::move(out_);
                    out_ = std::move(saved);
                    return std::format("([&]() {{\n{}}})()", body);
                },
                [&](const IfExpr& e) -> std::string {
                    const bool has_else = e.else_branch.has_value();
                    const bool expr_val = has_else && e.then_branch.tail_expr != nullptr;
                    const std::string cond = emit_expr(*e.condition);

                    std::string saved = std::move(out_);
                    out_.clear();
                    emit_block_body(e.then_branch, 1, expr_val);
                    std::string then_body = std::move(out_);

                    if (!has_else) {
                        out_ = std::move(saved);
                        return std::format("([&]() {{ if ({}) {{\n{}}}; }})()", cond, then_body);
                    }

                    out_.clear();
                    if (const auto* eb = std::get_if<BlockExpr>(&(*e.else_branch)->node)) {
                        emit_block_body(*eb, 1, expr_val);
                    } else if (expr_val) {
                        out_ += "    return " + emit_expr(**e.else_branch) + ";\n";
                    } else {
                        out_ += "    " + emit_expr(**e.else_branch) + ";\n";
                    }
                    std::string else_body = std::move(out_);
                    out_ = std::move(saved);

                    return std::format(
                        "nox_rt::cond_eval({}, [&]() {{\n{}}}, [&]() {{\n{}}})",
                        cond, then_body, else_body
                    );
                },
                [&](const IfLetExpr& e) -> std::string {
                    const bool has_else = e.else_branch.has_value();
                    const bool expr_val = has_else && e.then_branch.tail_expr != nullptr;
                    const std::string opt_expr = emit_expr(*e.failable_expr);

                    std::string saved = std::move(out_);
                    out_.clear();
                    emit_block_body(e.then_branch, 1, expr_val);
                    std::string then_body = std::move(out_);

                    if (!has_else) {
                        out_ = std::move(saved);
                        return std::format(
                            "([&]() {{ if (auto _nox_opt = {}; _nox_opt.has_value()) {{ auto {} = *_nox_opt;\n{}}} }})()",
                            opt_expr, e.binding_name, then_body
                        );
                    }

                    out_.clear();
                    if (const auto* eb = std::get_if<BlockExpr>(&(*e.else_branch)->node)) {
                        emit_block_body(*eb, 1, expr_val);
                    } else if (expr_val) {
                        out_ += "    return " + emit_expr(**e.else_branch) + ";\n";
                    } else {
                        out_ += "    " + emit_expr(**e.else_branch) + ";\n";
                    }
                    std::string else_body = std::move(out_);
                    out_ = std::move(saved);

                    return std::format(
                        "nox_rt::if_let_eval({}, [&](auto {}) {{\n{}}}, [&]() {{\n{}}})",
                        opt_expr, e.binding_name, then_body, else_body
                    );
                },
                [&](const MatchExpr& e) -> std::string {
                    std::string saved = std::move(out_);
                    out_.clear();
                    out_ += std::format("const auto _nox_subj = {};\n", emit_expr(*e.subject));
                    bool first = true;
                    for (const auto& arm : e.arms) {
                        if (arm.pattern) {
                            const auto* ev_pat = std::get_if<EnumVariantExpr>(&(*arm.pattern)->node);
                            if (ev_pat && tagged_enum_types_.contains(ev_pat->enum_name)) {
                                out_ += std::format("{}(const auto* _nox_ev = std::get_if<{}::{}_V>(&_nox_subj._v)) {{\n",
                                    first ? "if " : "else if ",
                                    ev_pat->enum_name, ev_pat->variant_name);
                                out_ += "    (void)_nox_ev;\n";
                                for (std::size_t bi = 0; bi < arm.bindings.size(); ++bi) {
                                    if (arm.bindings[bi] != "_") {
                                        out_ += std::format("    const auto& {} = _nox_ev->_{};\n", arm.bindings[bi], bi);
                                    }
                                }
                                out_ += std::format("    return {};\n}}\n", emit_expr(*arm.body));
                            } else {
                                out_ += std::format("{}(_nox_subj == {}) {{ return {}; }}\n",
                                    first ? "if " : "else if ",
                                    emit_expr(**arm.pattern),
                                    emit_expr(*arm.body));
                            }
                        } else {
                            out_ += std::format("{} {{ return {}; }}\n",
                                first ? "" : "else",
                                emit_expr(*arm.body));
                        }
                        first = false;
                    }
                    // Safety unreachable fallback if enum match was exhaustive without wildcard
                    if (!e.arms.empty() && e.arms.back().pattern.has_value()) {
                        out_ += "throw std::runtime_error(\"non-exhaustive match\");\n";
                    }
                    std::string body = std::move(out_);
                    out_ = std::move(saved);
                    return std::format("([&]() {{\n{}}})()", body);
                },
                [&](const AwaitExpr& e) -> std::string {
                    return std::format("(co_await ({}).await_next())", emit_expr(*e.signal_expr));
                },
                [&](const SpawnExpr& e) -> std::string {
                    const bool prev_s = in_suspends_;
                    in_suspends_ = true;
                    std::string body_code;
                    if (const auto* blk = std::get_if<BlockExpr>(&e.body->node)) {
                        std::string saved = std::move(out_);
                        out_.clear();
                        emit_block_body(*blk, 1, /*return_tail=*/false);
                        body_code = std::move(out_);
                        out_ = std::move(saved);
                    } else {
                        body_code = "    " + emit_expr(*e.body) + ";\n";
                    }
                    in_suspends_ = prev_s;
                    const std::string task_lambda = std::format(
                        "nox_rt::run_coro([=]() -> nox_rt::Task<void> {{\n    nox_rt::BranchScope _nox_branches; (void)_nox_branches;\n{}    co_return;\n}})",
                        body_code
                    );
                    if (e.is_branch) {
                        return std::format("_nox_branches.add({})", task_lambda);
                    }
                    return std::format("nox_rt::spawn_task({})", task_lambda);
                },
                [&](const ConcurrencyExpr& e) -> std::string {
                    const int mode = (e.kind == ConcurrencyKind::Race) ? 0
                        : (e.kind == ConcurrencyKind::Sync ? 1 : 2);
                    const bool prev_s = in_suspends_;
                    in_suspends_ = true;
                    std::string vec_build = "([&]() { std::vector<nox_rt::Task<void>> _ts; ";
                    for (const auto& br : e.branches) {
                        std::string saved = std::move(out_);
                        out_.clear();
                        if (const auto* es = std::get_if<ExprStmt>(&br->node)) {
                            if (const auto* blk = std::get_if<BlockExpr>(&es->expr->node)) {
                                emit_block_body(*blk, 1, /*return_tail=*/false);
                            } else {
                                emit_stmt(*br, 1);
                            }
                        } else {
                            emit_stmt(*br, 1);
                        }
                        std::string bcode = std::move(out_);
                        out_ = std::move(saved);
                        vec_build += std::format(
                            "_ts.push_back(nox_rt::run_coro([=]() -> nox_rt::Task<void> {{ nox_rt::BranchScope _nox_branches; (void)_nox_branches;\n{}    co_return;\n}})); ",
                            bcode
                        );
                    }
                    in_suspends_ = prev_s;
                    vec_build += "return _ts; })()";
                    return std::format("(co_await nox_rt::join_tasks({}, {}, &_nox_branches))", mode, vec_build);
                },
                [&](const LambdaExpr& e) -> std::string {
                    std::string ps;
                    for (std::size_t i = 0; i < e.params.size(); ++i) {
                        if (i > 0) ps += ", ";
                        std::string pt = e.params[i].type ? map_type_expr(*e.params[i].type) : "auto";
                        ps += std::format("{} {}", pt, e.params[i].name);
                    }
                    std::string ret_spec;
                    if (e.return_type) {
                        ret_spec = " -> " + map_type_expr(*e.return_type);
                    }
                    if (const auto* blk = std::get_if<BlockExpr>(&e.body->node)) {
                        const bool returns_val = blk->tail_expr != nullptr &&
                            (!e.return_type || e.return_type->name != "void");
                        std::string saved = std::move(out_);
                        out_.clear();
                        emit_block_body(*blk, 1, returns_val);
                        std::string body = std::move(out_);
                        out_ = std::move(saved);
                        return std::format("[=]({}){} {{\n{}}}", ps, ret_spec, body);
                    }
                    if (e.return_type && e.return_type->name == "void") {
                        return std::format("[=]({}) -> void {{ {}; }}", ps, emit_expr(*e.body));
                    }
                    return std::format("[=]({}){} {{ return {}; }}", ps, ret_spec, emit_expr(*e.body));
                },
            },
            expr.node
        );
    }

    void emit_dll_exports(const Program& program) {
        out_ += "\n// =========================================================================\n";
        out_ += "// Noxiouse Native AOT DLL C-ABI Exports\n";
        out_ += "// =========================================================================\n";
        out_ += "#if defined(_WIN32)\n#define NOX_AOT_EXPORT __declspec(dllexport)\n#else\n#define NOX_AOT_EXPORT __attribute__((visibility(\"default\")))\n#endif\n\n";
        out_ += "struct NoxAOTInstanceBase {\n";
        out_ += "    virtual ~NoxAOTInstanceBase() = default;\n";
        out_ += "    virtual bool implements(std::uint32_t cb) const = 0;\n";
        out_ += "    virtual void invoke(std::uint32_t cb, float arg) = 0;\n";
        out_ += "    virtual void invoke_physics(std::uint32_t ev, std::int64_t other) = 0;\n";
        out_ += "};\n\n";

        std::vector<const TypeDeclStmt*> comp_types;
        for (const auto& stmt : program.statements) {
            if (const auto* td = std::get_if<TypeDeclStmt>(&stmt->node)) {
                if (!td->type_params.empty() || td->kind == TypeDeclKind::Struct) continue;
                comp_types.push_back(td);

                bool has_entity_id = false;
                for (const auto& f : td->fields) {
                    if (f.name == "entity_id") has_entity_id = true;
                }
                auto has_m = [&](std::string_view n) {
                    return std::any_of(td->methods.begin(), td->methods.end(), [&](const FuncDeclStmt& m) { return m.name == n; });
                };
                const bool m_create = has_m("on_create");
                const bool m_update = has_m("on_update");
                const bool m_destroy = has_m("on_destroy");
                const bool m_reload = has_m("on_after_reload");
                const bool m_fixed = has_m("on_fixed_update");
                const bool m_late = has_m("on_late_update");
                const bool m_col2d = has_m("on_collision_enter_2d");
                const bool m_trig2d = has_m("on_trigger_enter_2d");

                out_ += std::format("struct NoxAOTWrap_{} final : NoxAOTInstanceBase {{\n", td->name);
                out_ += std::format("    {} obj;\n", td->name);
                out_ += std::format("    explicit NoxAOTWrap_{}(std::int64_t eid) : obj(nox_rt::make_ptr<{}_Obj>()) {{\n", td->name, td->name);
                if (has_entity_id) {
                    out_ += "        obj->entity_id = eid;\n";
                } else {
                    out_ += "        (void)eid;\n";
                }
                out_ += "    }\n";
                out_ += "    bool implements(std::uint32_t cb) const override {\n";
                out_ += "        switch (cb) {\n";
                if (m_create)  out_ += "            case 0: return true;\n";
                if (m_update)  out_ += "            case 1: return true;\n";
                if (m_destroy) out_ += "            case 2: return true;\n";
                if (m_reload)  out_ += "            case 3: return true;\n";
                if (m_fixed)   out_ += "            case 4: return true;\n";
                if (m_late)    out_ += "            case 5: return true;\n";
                out_ += "            default: return false;\n";
                out_ += "        }\n    }\n";
                out_ += "    void invoke(std::uint32_t cb, float arg) override {\n";
                out_ += "        (void)arg;\n";
                out_ += "        switch (cb) {\n";
                if (m_create)  out_ += "            case 0: obj->on_create(); break;\n";
                if (m_update)  out_ += "            case 1: obj->on_update(static_cast<double>(arg)); break;\n";
                if (m_destroy) out_ += "            case 2: obj->on_destroy(); break;\n";
                if (m_reload)  out_ += "            case 3: obj->on_after_reload(); break;\n";
                if (m_fixed)   out_ += "            case 4: obj->on_fixed_update(static_cast<double>(arg)); break;\n";
                if (m_late)    out_ += "            case 5: obj->on_late_update(static_cast<double>(arg)); break;\n";
                out_ += "            default: break;\n";
                out_ += "        }\n    }\n";
                out_ += "    void invoke_physics(std::uint32_t ev, std::int64_t other) override {\n";
                out_ += "        (void)other;\n";
                out_ += "        switch (ev) {\n";
                if (m_col2d)  out_ += "            case 0: obj->on_collision_enter_2d(other); break;\n";
                if (m_trig2d) out_ += "            case 2: obj->on_trigger_enter_2d(other); break;\n";
                out_ += "            default: break;\n";
                out_ += "        }\n    }\n";
                out_ += "};\n\n";
            }
        }

        out_ += "static std::string_view nox_aot_short_name(const char* name) {\n";
        out_ += "    if (!name) return {};\n";
        out_ += "    std::string_view sv(name);\n";
        out_ += "    const auto dot = sv.rfind('.');\n";
        out_ += "    return (dot == std::string_view::npos) ? sv : sv.substr(dot + 1);\n";
        out_ += "}\n\n";

        out_ += "extern \"C\" {\n";
        out_ += "NOX_AOT_EXPORT std::uint32_t NoxAOT_GetAbiVersion() { return kNoxAOTAbiVersion; }\n";
        out_ += "NOX_AOT_EXPORT void NoxAOT_Init(const NoxAOTHostAPI* host) { g_nox_host = host; }\n";
        out_ += "NOX_AOT_EXPORT void NoxAOT_Shutdown() { nox_rt::g_sched.clear(); g_nox_host = nullptr; }\n";
        out_ += "NOX_AOT_EXPORT bool NoxAOT_HasType(const char* name) {\n";
        out_ += "    const auto s = nox_aot_short_name(name);\n";
        for (const auto* td : comp_types) {
            out_ += std::format("    if (s == \"{}\") return true;\n", td->name);
        }
        out_ += "    return false;\n}\n";
        out_ += "NOX_AOT_EXPORT void* NoxAOT_CreateInstance(const char* name, std::int64_t eid) {\n";
        out_ += "    const auto s = nox_aot_short_name(name);\n";
        for (const auto* td : comp_types) {
            out_ += std::format("    if (s == \"{}\") return new NoxAOTWrap_{}(eid);\n", td->name, td->name);
        }
        out_ += "    return nullptr;\n}\n";
        out_ += "NOX_AOT_EXPORT void NoxAOT_DestroyInstance(void* inst) {\n";
        out_ += "    if (!inst) return;\n";
        out_ += "    auto* base = static_cast<NoxAOTInstanceBase*>(inst);\n";
        out_ += "    base->invoke(2, 0.0f);\n";
        out_ += "    delete base;\n}\n";
        out_ += "NOX_AOT_EXPORT bool NoxAOT_Implements(void* inst, std::uint32_t cb) {\n";
        out_ += "    return inst ? static_cast<NoxAOTInstanceBase*>(inst)->implements(cb) : false;\n}\n";
        out_ += "NOX_AOT_EXPORT void NoxAOT_Invoke(void* inst, std::uint32_t cb, float arg) {\n";
        out_ += "    if (inst) static_cast<NoxAOTInstanceBase*>(inst)->invoke(cb, arg);\n}\n";
        out_ += "NOX_AOT_EXPORT void NoxAOT_InvokePhysics(void* inst, std::uint32_t ev, std::int64_t other) {\n";
        out_ += "    if (inst) static_cast<NoxAOTInstanceBase*>(inst)->invoke_physics(ev, other);\n}\n";
        out_ += "NOX_AOT_EXPORT void NoxAOT_TickClock(float dt) { nox_rt::g_sched.tick(static_cast<double>(dt)); }\n";
        out_ += "NOX_AOT_EXPORT void NoxAOT_ClearClock() { nox_rt::g_sched.clear(); }\n";
        out_ += "} // extern \"C\"\n";
    }

    DiagnosticEngine& diag_;
    const SourceFile* source_ = nullptr;
    CppCodegenOptions options_;
    std::size_t last_emitted_line_ = 0;
    std::string out_;
    std::unordered_set<std::string> struct_types_;
    std::unordered_set<std::string> class_types_;
    std::unordered_set<std::string> enum_types_;
    std::unordered_set<std::string> tagged_enum_types_;
    std::unordered_set<std::string> decides_funcs_;
    std::unordered_set<std::string> suspends_funcs_;
    std::unordered_set<std::string> suspends_methods_;
    bool in_decides_ = false;
    bool decides_returns_void_ = false;
    bool in_transacts_ = false;
    bool in_suspends_ = false;
    bool in_class_method_ = false;
    bool uses_multi_iface_ = false;
    std::size_t temp_id_ = 0;
};

} // namespace

std::expected<std::string, std::string> CppCodegen::generate(
    const Program& program,
    DiagnosticEngine& diagnostics,
    const SourceFile* source,
    const CppCodegenOptions& options
) {
    Emitter emitter(diagnostics, source, options);
    return emitter.emit(program);
}

} // namespace nox
