#include "nox/bytecode_io.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <format>
#include <fstream>
#include <utility>

namespace nox {

namespace {

class BinWriter {
public:
    void write_u8(std::uint8_t v) { buf_.push_back(v); }

    void write_u16(std::uint16_t v) {
        buf_.push_back(static_cast<std::uint8_t>(v & 0xFF));
        buf_.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
    }

    void write_u32(std::uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            buf_.push_back(static_cast<std::uint8_t>((v >> (i * 8)) & 0xFF));
        }
    }

    void write_u64(std::uint64_t v) {
        for (int i = 0; i < 8; ++i) {
            buf_.push_back(static_cast<std::uint8_t>((v >> (i * 8)) & 0xFF));
        }
    }

    void write_i64(std::int64_t v) { write_u64(static_cast<std::uint64_t>(v)); }

    void write_f64(double v) { write_u64(std::bit_cast<std::uint64_t>(v)); }

    void write_string(const std::string& s) {
        write_u32(static_cast<std::uint32_t>(s.size()));
        buf_.insert(buf_.end(), s.begin(), s.end());
    }

    void write_string_vec(const std::vector<std::string>& vec) {
        write_u32(static_cast<std::uint32_t>(vec.size()));
        for (const auto& s : vec) write_string(s);
    }

    void write_chunk(const BytecodeChunk& c) {
        write_u32(static_cast<std::uint32_t>(c.code.size()));
        buf_.insert(buf_.end(), c.code.begin(), c.code.end());

        write_u32(static_cast<std::uint32_t>(c.spans.size()));
        for (const auto& sp : c.spans) {
            write_u32(static_cast<std::uint32_t>(sp.start));
            write_u32(static_cast<std::uint32_t>(sp.length));
        }

        write_u32(static_cast<std::uint32_t>(c.constants.size()));
        for (const auto& cv : c.constants) {
            if (std::holds_alternative<std::int64_t>(cv)) {
                write_u8(0);
                write_i64(std::get<std::int64_t>(cv));
            } else if (std::holds_alternative<double>(cv)) {
                write_u8(1);
                write_f64(std::get<double>(cv));
            } else {
                write_u8(2);
                write_string(std::get<std::string>(cv));
            }
        }
    }

    void write_function(const CompiledFunction& fn) {
        write_string(fn.name);
        write_string_vec(fn.param_names);
        write_string_vec(fn.param_types);
        write_string_vec(fn.local_names);
        write_u32(static_cast<std::uint32_t>(fn.param_defaults.size()));
        for (const auto& def : fn.param_defaults) {
            write_u8(def ? 1 : 0);
            if (def) write_function(*def);
        }
        write_string(fn.return_type);
        write_u16(fn.local_count);
        write_u16(fn.capture_count);
        const std::uint8_t flags =
            static_cast<std::uint8_t>(
                (fn.is_method ? 1u : 0u) |
                (fn.decides ? 2u : 0u) |
                (fn.suspends ? 4u : 0u) |
                (fn.transacts ? 8u : 0u)
            );
        write_u8(flags);
        write_chunk(fn.chunk);
    }

    void write_type(const CompiledType& t) {
        write_u8(static_cast<std::uint8_t>(t.kind));
        write_string(t.name);

        write_u32(static_cast<std::uint32_t>(t.fields.size()));
        for (const auto& f : t.fields) {
            write_string(f.name);
            write_string(f.type_name);
            write_u8(f.is_mutable ? 1 : 0);
            write_string_vec(f.attributes);
            std::vector<std::string> meta_keys;
            meta_keys.reserve(f.export_meta.size());
            for (const auto& [k, _] : f.export_meta) meta_keys.push_back(k);
            std::sort(meta_keys.begin(), meta_keys.end());
            write_u32(static_cast<std::uint32_t>(meta_keys.size()));
            for (const auto& k : meta_keys) {
                write_string(k);
                write_string(f.export_meta.at(k));
            }
            write_u8(f.default_fn.has_value() ? 1 : 0);
            if (f.default_fn) write_function(*f.default_fn);
        }

        write_u32(static_cast<std::uint32_t>(t.signals.size()));
        for (const auto& s : t.signals) {
            write_string(s.name);
            write_string_vec(s.param_types);
        }

        std::vector<std::string> mnames;
        mnames.reserve(t.methods.size());
        for (const auto& [k, _] : t.methods) mnames.push_back(k);
        std::sort(mnames.begin(), mnames.end());
        write_u32(static_cast<std::uint32_t>(mnames.size()));
        for (const auto& k : mnames) {
            write_string(k);
            write_function(t.methods.at(k));
        }
    }

    std::vector<std::uint8_t> take() { return std::move(buf_); }

private:
    std::vector<std::uint8_t> buf_;
};

class BinReader {
public:
    explicit BinReader(std::span<const std::uint8_t> data) : data_(data) {}

    bool read_u8(std::uint8_t& out) {
        if (pos_ + 1 > data_.size()) return fail("unexpected EOF reading u8");
        out = data_[pos_++];
        return true;
    }

    bool read_u16(std::uint16_t& out) {
        if (pos_ + 2 > data_.size()) return fail("unexpected EOF reading u16");
        out = static_cast<std::uint16_t>(data_[pos_]) |
              static_cast<std::uint16_t>(static_cast<std::uint16_t>(data_[pos_ + 1]) << 8);
        pos_ += 2;
        return true;
    }

    bool read_u32(std::uint32_t& out) {
        if (pos_ + 4 > data_.size()) return fail("unexpected EOF reading u32");
        out = 0;
        for (int i = 0; i < 4; ++i) {
            out |= static_cast<std::uint32_t>(data_[pos_ + i]) << (i * 8);
        }
        pos_ += 4;
        return true;
    }

    bool read_u64(std::uint64_t& out) {
        if (pos_ + 8 > data_.size()) return fail("unexpected EOF reading u64");
        out = 0;
        for (int i = 0; i < 8; ++i) {
            out |= static_cast<std::uint64_t>(data_[pos_ + i]) << (i * 8);
        }
        pos_ += 8;
        return true;
    }

    bool read_string(std::string& out) {
        std::uint32_t len = 0;
        if (!read_u32(len)) return false;
        if (pos_ + len > data_.size()) return fail("unexpected EOF reading string");
        out.assign(reinterpret_cast<const char*>(data_.data() + pos_), len);
        pos_ += len;
        return true;
    }

    bool read_string_vec(std::vector<std::string>& out) {
        std::uint32_t n = 0;
        if (!read_u32(n)) return false;
        out.resize(n);
        for (std::uint32_t i = 0; i < n; ++i) {
            if (!read_string(out[i])) return false;
        }
        return true;
    }

    bool read_chunk(BytecodeChunk& c) {
        std::uint32_t code_len = 0;
        if (!read_u32(code_len)) return false;
        if (pos_ + code_len > data_.size()) return fail("unexpected EOF reading bytecode");
        c.code.assign(data_.begin() + static_cast<std::ptrdiff_t>(pos_),
                      data_.begin() + static_cast<std::ptrdiff_t>(pos_ + code_len));
        pos_ += code_len;

        std::uint32_t span_len = 0;
        if (!read_u32(span_len)) return false;
        c.spans.resize(span_len);
        for (std::uint32_t i = 0; i < span_len; ++i) {
            std::uint32_t s = 0, len = 0;
            if (!read_u32(s) || !read_u32(len)) return false;
            c.spans[i] = SourceSpan{.start = s, .length = len};
        }

        std::uint32_t const_len = 0;
        if (!read_u32(const_len)) return false;
        c.constants.reserve(const_len);
        for (std::uint32_t i = 0; i < const_len; ++i) {
            std::uint8_t tag = 0;
            if (!read_u8(tag)) return false;
            if (tag == 0) {
                std::uint64_t raw = 0;
                if (!read_u64(raw)) return false;
                c.constants.emplace_back(static_cast<std::int64_t>(raw));
            } else if (tag == 1) {
                std::uint64_t raw = 0;
                if (!read_u64(raw)) return false;
                c.constants.emplace_back(std::bit_cast<double>(raw));
            } else if (tag == 2) {
                std::string s;
                if (!read_string(s)) return false;
                c.constants.emplace_back(std::move(s));
            } else {
                return fail(std::format("invalid constant tag {}", tag));
            }
        }
        return true;
    }

    bool read_function(CompiledFunction& fn) {
        if (!read_string(fn.name)) return false;
        if (!read_string_vec(fn.param_names)) return false;
        if (!read_string_vec(fn.param_types)) return false;
        if (!read_string_vec(fn.local_names)) return false;

        std::uint32_t def_n = 0;
        if (!read_u32(def_n)) return false;
        fn.param_defaults.resize(def_n);
        for (std::uint32_t i = 0; i < def_n; ++i) {
            std::uint8_t has = 0;
            if (!read_u8(has)) return false;
            if (has) {
                auto sub = std::make_shared<CompiledFunction>();
                if (!read_function(*sub)) return false;
                fn.param_defaults[i] = std::move(sub);
            }
        }

        if (!read_string(fn.return_type)) return false;
        if (!read_u16(fn.local_count)) return false;
        if (!read_u16(fn.capture_count)) return false;
        std::uint8_t flags = 0;
        if (!read_u8(flags)) return false;
        fn.is_method = (flags & 1u) != 0;
        fn.decides = (flags & 2u) != 0;
        fn.suspends = (flags & 4u) != 0;
        fn.transacts = (flags & 8u) != 0;
        return read_chunk(fn.chunk);
    }

    bool read_type(CompiledType& t) {
        std::uint8_t kind_raw = 0;
        if (!read_u8(kind_raw)) return false;
        t.kind = static_cast<TypeDeclKind>(kind_raw);
        if (!read_string(t.name)) return false;

        std::uint32_t field_n = 0;
        if (!read_u32(field_n)) return false;
        t.fields.resize(field_n);
        for (std::uint32_t i = 0; i < field_n; ++i) {
            auto& f = t.fields[i];
            std::uint8_t mut_b = 0;
            if (!read_string(f.name) || !read_string(f.type_name) || !read_u8(mut_b)) return false;
            f.is_mutable = (mut_b != 0);
            if (!read_string_vec(f.attributes)) return false;

            std::uint32_t meta_n = 0;
            if (!read_u32(meta_n)) return false;
            for (std::uint32_t m = 0; m < meta_n; ++m) {
                std::string k, v;
                if (!read_string(k) || !read_string(v)) return false;
                f.export_meta[std::move(k)] = std::move(v);
            }

            std::uint8_t has_def = 0;
            if (!read_u8(has_def)) return false;
            if (has_def) {
                CompiledFunction def_fn;
                if (!read_function(def_fn)) return false;
                f.default_fn = std::move(def_fn);
            }
        }

        std::uint32_t sig_n = 0;
        if (!read_u32(sig_n)) return false;
        t.signals.resize(sig_n);
        for (std::uint32_t i = 0; i < sig_n; ++i) {
            if (!read_string(t.signals[i].name) || !read_string_vec(t.signals[i].param_types)) return false;
        }

        std::uint32_t meth_n = 0;
        if (!read_u32(meth_n)) return false;
        for (std::uint32_t i = 0; i < meth_n; ++i) {
            std::string mname;
            CompiledFunction mfn;
            if (!read_string(mname) || !read_function(mfn)) return false;
            t.methods[std::move(mname)] = std::move(mfn);
        }
        return true;
    }

    const std::string& error() const noexcept { return error_; }

private:
    bool fail(std::string msg) {
        error_ = std::move(msg);
        return false;
    }

    std::span<const std::uint8_t> data_;
    std::size_t pos_ = 0;
    std::string error_;
};

} // namespace

std::expected<std::vector<std::uint8_t>, std::string> serialize_module(const CompiledModule& module) {
    BinWriter w;
    // Magic "NOXC" + version
    w.write_u8('N');
    w.write_u8('O');
    w.write_u8('X');
    w.write_u8('C');
    w.write_u32(kNoxcFormatVersion);

    w.write_string(module.name);
    w.write_function(module.top_level);

    std::vector<std::string> fn_names;
    fn_names.reserve(module.functions.size());
    for (const auto& [k, _] : module.functions) fn_names.push_back(k);
    std::sort(fn_names.begin(), fn_names.end());
    w.write_u32(static_cast<std::uint32_t>(fn_names.size()));
    for (const auto& k : fn_names) {
        w.write_string(k);
        w.write_function(module.functions.at(k));
    }

    std::vector<std::string> type_names;
    type_names.reserve(module.types.size());
    for (const auto& [k, _] : module.types) type_names.push_back(k);
    std::sort(type_names.begin(), type_names.end());
    w.write_u32(static_cast<std::uint32_t>(type_names.size()));
    for (const auto& k : type_names) {
        w.write_string(k);
        w.write_type(module.types.at(k));
    }

    return w.take();
}

std::expected<CompiledModule, std::string> deserialize_module(std::span<const std::uint8_t> bytes) {
    if (bytes.size() < 8 ||
        bytes[0] != 'N' || bytes[1] != 'O' || bytes[2] != 'X' || bytes[3] != 'C') {
        return std::unexpected("invalid `.noxc` file: missing NOXC magic header");
    }

    BinReader r(bytes.subspan(4));
    std::uint32_t version = 0;
    if (!r.read_u32(version)) {
        return std::unexpected(r.error());
    }
    if (version != kNoxcFormatVersion) {
        return std::unexpected(std::format(
            "unsupported `.noxc` bytecode version {} (expected {})",
            version, kNoxcFormatVersion
        ));
    }

    CompiledModule mod;
    if (!r.read_string(mod.name) || !r.read_function(mod.top_level)) {
        return std::unexpected(r.error());
    }

    std::uint32_t fn_count = 0;
    if (!r.read_u32(fn_count)) return std::unexpected(r.error());
    for (std::uint32_t i = 0; i < fn_count; ++i) {
        std::string key;
        CompiledFunction fn;
        if (!r.read_string(key) || !r.read_function(fn)) {
            return std::unexpected(r.error());
        }
        mod.functions[std::move(key)] = std::move(fn);
    }

    std::uint32_t type_count = 0;
    if (!r.read_u32(type_count)) return std::unexpected(r.error());
    for (std::uint32_t i = 0; i < type_count; ++i) {
        std::string key;
        CompiledType ct;
        if (!r.read_string(key) || !r.read_type(ct)) {
            return std::unexpected(r.error());
        }
        mod.types[std::move(key)] = std::move(ct);
    }

    return mod;
}

std::expected<void, std::string> save_module_file(
    const std::filesystem::path& path,
    const CompiledModule& module
) {
    auto bytes = serialize_module(module);
    if (!bytes) return std::unexpected(bytes.error());

    if (path.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
    }
    std::ofstream out(path, std::ios::binary);
    if (!out) {
        return std::unexpected(std::format("could not open `{}` for writing", path.string()));
    }
    out.write(reinterpret_cast<const char*>(bytes->data()), static_cast<std::streamsize>(bytes->size()));
    if (!out) {
        return std::unexpected(std::format("failed writing `.noxc` cache `{}`", path.string()));
    }
    return {};
}

std::expected<CompiledModule, std::string> load_module_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        return std::unexpected(std::format("could not open `.noxc` file `{}`", path.string()));
    }
    const auto sz = in.tellg();
    if (sz < 0) {
        return std::unexpected(std::format("failed reading size of `{}`", path.string()));
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(sz));
    in.seekg(0, std::ios::beg);
    if (sz > 0) {
        in.read(reinterpret_cast<char*>(bytes.data()), sz);
        if (!in) {
            return std::unexpected(std::format("failed reading `.noxc` file `{}`", path.string()));
        }
    }
    return deserialize_module(bytes);
}

} // namespace nox
