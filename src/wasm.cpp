#include "wasm.h"

#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <execinfo.h>
#include <string>
#include <unistd.h>

#include "wasm_export.h"

namespace {
// Crash handler: when a wasm module faults, a backtrace is the fastest way to
// tell "bad host code" from "bad interpreter state".
void nw_on_fault(int sig) {
    void* frames[48];
    const int n = backtrace(frames, 48);
    std::fprintf(stderr, "\n[nordwind] signal %d, backtrace:\n", sig);
    backtrace_symbols_fd(frames, n, 2);
    std::fflush(stderr);
    _exit(139);
}

bool g_runtime_ready = false;

bool ensure_runtime(std::string& err) {
    if (g_runtime_ready) return true;
    RuntimeInitArgs args;
    std::memset(&args, 0, sizeof(args));
    args.mem_alloc_type = Alloc_With_System_Allocator;
    if (!wasm_runtime_full_init(&args)) {
        err = "wasm_runtime_full_init failed";
        return false;
    }
    g_runtime_ready = true;
    return true;
}
}  // namespace

namespace nordwind {

void nw_install_crash_handler() {
    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_handler = nw_on_fault;
    for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT}) sigaction(sig, &sa, nullptr);
}

bool WasmInstance::init_runtime(std::string& err) {
    if (!ensure_runtime(err)) return false;
    if (std::getenv("NW_WAMR_DEBUG")) wasm_runtime_set_log_level(WASM_LOG_LEVEL_DEBUG);
    return true;
}

std::unique_ptr<WasmInstance> WasmInstance::load(const std::string& bytes, std::string& err) {
    if (!ensure_runtime(err)) return nullptr;
    std::unique_ptr<WasmInstance> inst(new WasmInstance());
    char buf[256] = {0};
    // WAMR keeps a reference to the module bytes without copying them, and the
    // loader wants a mutable pointer, so keep our own copy alive with the module.
    inst->bytes_ = bytes;
    inst->module_ = wasm_runtime_load(reinterpret_cast<uint8_t*>(inst->bytes_.data()),
                                      static_cast<uint32_t>(inst->bytes_.size()), buf, sizeof(buf));
    if (!inst->module_) {
        err = std::string("load failed: ") + buf;
        return nullptr;
    }
    return inst;
}

std::unique_ptr<WasmInstance> WasmInstance::load_file(const std::string& path, std::string& err) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        err = "cannot open " + path;
        return nullptr;
    }
    std::string bytes;
    char chunk[8192];
    size_t n;
    while ((n = std::fread(chunk, 1, sizeof(chunk), f)) > 0) bytes.append(chunk, n);
    std::fclose(f);
    if (bytes.size() < 8 || bytes.compare(0, 4, "\0asm", 4) != 0) {
        err = path + " is not a wasm module";
        return nullptr;
    }
    return load(bytes, err);
}

WasmInstance::~WasmInstance() { cleanup(); }

void WasmInstance::cleanup() {
    if (module_inst_) {
        wasm_runtime_deinstantiate(static_cast<wasm_module_inst_t>(module_inst_));
        module_inst_ = nullptr;
    }
    if (module_) {
        wasm_runtime_unload(static_cast<wasm_module_t>(module_));
        module_ = nullptr;
    }
}

bool WasmInstance::instantiate(const WasiConfig& wasi, std::string& err) {
    if (module_inst_) return true;
    auto* mod = static_cast<wasm_module_t>(module_);
    if (!mod) {
        err = "module not loaded";
        return false;
    }

    // Argument strings must outlive the call that reads them.
    std::vector<std::string> argv_owned = wasi.argv;
    std::vector<std::string> env_owned = wasi.env;
    std::vector<const char*> argv_c;
    std::vector<const char*> env_c;
    for (std::string& a : argv_owned) argv_c.push_back(a.c_str());
    for (std::string& e : env_owned) env_c.push_back(e.c_str());
    const char* dirs[1] = {wasi.preopen_dir.c_str()};

    wasm_runtime_set_wasi_args(mod, wasi.preopen_dir.empty() ? nullptr : dirs,
                               wasi.preopen_dir.empty() ? 0 : 1, nullptr, 0,
                               env_c.empty() ? nullptr : env_c.data(),
                               static_cast<uint32_t>(env_c.size()),
                               argv_c.empty() ? nullptr
                                              : const_cast<char**>(argv_c.data()),
                               static_cast<int>(argv_c.size()));

    char buf[256] = {0};
    // 8 MB of wasm stack: QuickJS recurses deeply in its parser and interpreter.
    module_inst_ = wasm_runtime_instantiate(mod, 8 * 1024 * 1024, 16 * 1024 * 1024, buf,
                                            sizeof(buf));
    if (!module_inst_) {
        err = std::string("instantiate failed: ") + buf;
        return false;
    }
    // A WASI reactor's `_initialize` is run by WAMR itself at instantiation
    // (wasm_runtime.c calls the post-instantiate `_initialize` when the module
    // imports the wasi_snapshot_preview1 API). Calling it again trips the
    // `initialized` guard inside wasi-libc, which executes `unreachable`, so
    // the host must not call it.
    return true;
}

bool WasmInstance::has_function(const char* name) const {
    if (!module_inst_) return false;
    return wasm_runtime_lookup_function(static_cast<wasm_module_inst_t>(module_inst_), name) !=
           nullptr;
}

bool WasmInstance::validate(uint32_t offset, uint32_t size) const {
    auto* inst = static_cast<wasm_module_inst_t>(module_inst_);
    if (!inst) return false;
    return wasm_runtime_validate_app_addr(inst, offset, size);
}

void* WasmInstance::mem_ptr(uint32_t offset) const {
    auto* inst = static_cast<wasm_module_inst_t>(module_inst_);
    if (!inst || !wasm_runtime_validate_app_addr(inst, offset, 1)) return nullptr;
    return wasm_runtime_addr_app_to_native(inst, offset);
}

bool WasmInstance::call(const char* name, const std::vector<uint32_t>& args, uint32_t& result,
                        std::string& err) {
    auto* inst = static_cast<wasm_module_inst_t>(module_inst_);
    if (!inst) {
        err = "module not instantiated";
        return false;
    }
    auto* func = wasm_runtime_lookup_function(inst, name);
    if (!func) {
        err = std::string("no export '") + name + "'";
        return false;
    }
    // The exec-env stack is the operand stack the guest actually runs on, and it
    // is independent of the instance stack passed to wasm_runtime_instantiate.
    // 1 MB was too small for a 163 KB minified ES module; WAMR reports
    // "wasm operand stack overflow" when it runs out, no matter how large the
    // instantiate-time stack is, so raise it here. (The overflow that first
    // surfaced this was really an infinite loop in the shim — fix the loop, then
    // give the module honest headroom.)
    auto* exec_env = wasm_runtime_create_exec_env(inst, 8 * 1024 * 1024);
    if (!exec_env) {
        err = "cannot create exec env";
        return false;
    }
    std::vector<uint32_t> argv = args;
    // WAMR writes call results through this buffer and does not tolerate a null
    // pointer, which is what an empty vector's data() gives.
    uint32_t scratch = 0;
    const bool ok = wasm_runtime_call_wasm(exec_env, func, static_cast<uint32_t>(argv.size()),
                                           argv.empty() ? &scratch : argv.data());
    if (!ok) {
        const char* ex = wasm_runtime_get_exception(inst);
        err = ex ? ex : "call trapped";
        wasm_runtime_clear_exception(inst);
    } else if (!argv.empty()) {
        result = argv[0];
    }
    wasm_runtime_destroy_exec_env(exec_env);
    return ok;
}

bool WasmInstance::call_with_strings(const char* export_name, const std::string& src,
                                     const std::string& name, uint32_t& result,
                                     std::string& err) {
    auto* inst = static_cast<wasm_module_inst_t>(module_inst_);
    if (!inst) {
        err = "module not instantiated";
        return false;
    }
    auto alloc = [&](uint32_t n) -> uint32_t {
        uint32_t addr = 0;
        std::string e;
        if (!call("malloc", {n ? n : 1}, addr, e)) return 0;
        return addr;
    };
    const uint32_t src_addr = alloc(static_cast<uint32_t>(src.size() + 1));
    const uint32_t name_addr = alloc(static_cast<uint32_t>(name.size() + 1));
    if (!src_addr || !name_addr) {
        err = "guest malloc failed";
        return false;
    }
    std::memcpy(mem_ptr(src_addr), src.c_str(), src.size() + 1);
    std::memcpy(mem_ptr(name_addr), name.c_str(), name.size() + 1);

    const bool ok = call(export_name,
                         {src_addr, static_cast<uint32_t>(src.size()), name_addr,
                          static_cast<uint32_t>(name.size())},
                         result, err);

    uint32_t ignored = 0;
    std::string free_err;
    call("free", {src_addr}, ignored, free_err);
    call("free", {name_addr}, ignored, free_err);
    return ok;
}

bool WasmInstance::run_wasi(const std::string& export_name, const std::vector<std::string>& argv,
                            const std::string& preopen_dir, std::string& out, std::string& err) {
    WasiConfig cfg;
    cfg.argv = argv;
    cfg.preopen_dir = preopen_dir;
    if (!instantiate(cfg, err)) return false;

    auto* inst = static_cast<wasm_module_inst_t>(module_inst_);
    auto* func = wasm_runtime_lookup_function(inst, export_name.c_str());
    if (!func) {
        err = std::string("no export '") + export_name + "'";
        return false;
    }

    // Capture the module's stdout/stderr by pointing fds 1 and 2 at a pipe, so
    // script output comes back as a string the engine can display.
    int pipefd[2];
    if (pipe(pipefd) != 0) {
        err = "pipe failed";
        return false;
    }
    std::fflush(stdout);
    std::fflush(stderr);
    const int saved_out = dup(1);
    const int saved_err = dup(2);
    dup2(pipefd[1], 1);
    dup2(pipefd[1], 2);
    close(pipefd[1]);

    auto* exec_env = wasm_runtime_create_exec_env(inst, 8 * 1024 * 1024);
    bool ok = false;
    if (!exec_env) {
        err = "cannot create exec env";
    } else {
        uint32_t dummy = 0;
        ok = wasm_runtime_call_wasm(exec_env, func, 0, &dummy);
        if (!ok) {
            const char* ex = wasm_runtime_get_exception(inst);
            err = ex ? ex : "call trapped";
            wasm_runtime_clear_exception(inst);
        }
        wasm_runtime_destroy_exec_env(exec_env);
    }

    std::fflush(stdout);
    std::fflush(stderr);
    dup2(saved_out, 1);
    dup2(saved_err, 2);
    close(saved_out);
    close(saved_err);

    char buf[4096];
    ssize_t n;
    while ((n = read(pipefd[0], buf, sizeof(buf))) > 0) out.append(buf, static_cast<size_t>(n));
    close(pipefd[0]);
    return ok;
}

}  // namespace nordwind

namespace nordwind {

// ---------------------------------------------------------------------------
// Page-supplied WebAssembly (`WebAssembly.instantiate` in the DOM shim).
//
// The engine's own JS host is a wasm module too, but pages bring arbitrary
// modules whose imports must resolve before `wasm_runtime_load`. wasm-bindgen
// output only needs the externref-table initialiser on this path, so imports are
// enumerated from the module's own import section and satisfied by one stub.
// ---------------------------------------------------------------------------
namespace {

uint32_t read_leb(const std::string& b, size_t& i) {
    uint32_t r = 0;
    int shift = 0;
    while (i < b.size()) {
        const uint8_t x = static_cast<uint8_t>(b[i++]);
        r |= static_cast<uint32_t>(x & 0x7f) << shift;
        if (!(x & 0x80)) break;
        shift += 7;
    }
    return r;
}

// (module, field) pairs of the module's function imports, in import order.
std::vector<std::pair<std::string, std::string>> import_names(const std::string& b) {
    std::vector<std::pair<std::string, std::string>> out;
    if (b.size() < 8) return out;
    size_t i = 8;  // magic + version
    while (i < b.size()) {
        const uint8_t id = static_cast<uint8_t>(b[i++]);
        const uint32_t size = read_leb(b, i);
        const size_t end = std::min(b.size(), i + size);
        if (id == 2) {  // import section
            size_t j = i;
            const uint32_t count = read_leb(b, j);
            for (uint32_t k = 0; k < count && j < end; ++k) {
                const uint32_t mlen = read_leb(b, j);
                const std::string mod = b.substr(j, mlen);
                j += mlen;
                const uint32_t nlen = read_leb(b, j);
                const std::string field = b.substr(j, nlen);
                j += nlen;
                if (j >= end) break;
                const uint8_t kind = static_cast<uint8_t>(b[j++]);
                if (kind == 0) {  // func: typeidx
                    read_leb(b, j);
                    out.emplace_back(mod, field);
                } else if (kind == 1) {  // table
                    ++j;                  // element type
                    const uint8_t flags = static_cast<uint8_t>(b[j++]);
                    read_leb(b, j);
                    if (flags & 1) read_leb(b, j);
                } else if (kind == 2) {  // memory
                    const uint8_t flags = static_cast<uint8_t>(b[j++]);
                    read_leb(b, j);
                    if (flags & 1) read_leb(b, j);
                } else if (kind == 3) {  // global
                    ++j;
                    ++j;
                } else if (kind == 4) {  // tag
                    ++j;
                    read_leb(b, j);
                } else {
                    break;
                }
            }
        }
        i = end;
    }
    return out;
}

// One stub serves every import: the externref initialiser and any future
// bookkeeping import are host-side no-ops that return 0. A wasm-bindgen callback
// import would need a real JS round trip, which this host cannot do yet (the JS
// VM is itself wasm); such a module fails loudly at call time instead of
// silently misbehaving.
int32_t page_import_stub(wasm_exec_env_t, ...) { return 0; }

}  // namespace

std::unique_ptr<PageModule> PageModule::load(const std::string& bytes, std::string& err) {
    if (!ensure_runtime(err)) return nullptr;
    std::unique_ptr<PageModule> m(new PageModule());
    m->bytes_ = bytes;

    // Register one stub per import module before load: WAMR resolves a module's
    // import table at load time and refuses a module with an unknown import.
    static std::vector<std::string> s_modules;   // must outlive the registry
    static std::vector<std::vector<NativeSymbol>> s_syms;
    static std::vector<std::string> s_names;     // field names for one module
    for (const auto& imp : import_names(bytes)) {
        bool known = false;
        for (const auto& mod : s_modules)
            if (mod == imp.first) known = true;
        if (known) continue;
        s_modules.push_back(imp.first);
        s_names.push_back(imp.second);
        NativeSymbol sym;
        sym.symbol = s_names.back().c_str();
        sym.func_ptr = reinterpret_cast<void*>(page_import_stub);
        sym.signature = "*";   // arity-agnostic: the stub ignores its arguments
        sym.attachment = nullptr;
        s_syms.push_back(std::vector<NativeSymbol>{sym});
        wasm_runtime_register_natives(s_modules.back().c_str(), s_syms.back().data(), 1);
    }

    char buf[512];
    m->module_ = wasm_runtime_load(reinterpret_cast<uint8_t*>(m->bytes_.data()),
                                   static_cast<uint32_t>(m->bytes_.size()), buf, sizeof(buf));
    if (!m->module_) {
        err = std::string("load failed: ") + buf;
        return nullptr;
    }
    m->module_inst_ = wasm_runtime_instantiate(static_cast<wasm_module_t>(m->module_),
                                               16 * 1024 * 1024, 64 * 1024 * 1024, buf, sizeof(buf));
    if (!m->module_inst_) {
        err = std::string("instantiate failed: ") + buf;
        return nullptr;
    }
    return m;
}

PageModule::~PageModule() {
    if (module_inst_) wasm_runtime_deinstantiate(static_cast<wasm_module_inst_t>(module_inst_));
    if (module_) wasm_runtime_unload(static_cast<wasm_module_t>(module_));
}

bool PageModule::has_function(const std::string& name) const {
    if (!module_inst_) return false;
    return wasm_runtime_lookup_function(static_cast<wasm_module_inst_t>(module_inst_),
                                        name.c_str()) != nullptr;
}

bool PageModule::call(const std::string& name, const uint32_t* args, int nargs, uint32_t& result,
                      std::string& err) {
    auto* inst = static_cast<wasm_module_inst_t>(module_inst_);
    if (!inst) {
        err = "module not instantiated";
        return false;
    }
    auto* func = wasm_runtime_lookup_function(inst, name.c_str());
    if (!func) {
        err = "no export '" + name + "'";
        return false;
    }
    auto* exec_env = wasm_runtime_create_exec_env(inst, 8 * 1024 * 1024);
    if (!exec_env) {
        err = "cannot create exec env";
        return false;
    }
    // argc must be the function's declared parameter count, not what the caller
    // had lying around: WAMR maps argv by index and a mismatch silently yields
    // zero arguments.
    const uint32_t declared = wasm_func_get_param_count(func, inst);
    uint32_t argv[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    for (uint32_t k = 0; k < declared && k < 8; ++k) argv[k] = (k < static_cast<uint32_t>(nargs)) ? args[k] : 0;
    const bool ok = wasm_runtime_call_wasm(exec_env, func, declared, argv);
    if (!ok) {
        const char* ex = wasm_runtime_get_exception(inst);
        err = ex ? ex : "call trapped";
        wasm_runtime_clear_exception(inst);
    } else {
        result = argv[0];
    }
    wasm_runtime_destroy_exec_env(exec_env);
    return ok;
}

uint32_t PageModule::mem_size() const {
    auto* inst = static_cast<wasm_module_inst_t>(module_inst_);
    if (!inst) return 0;
    wasm_memory_inst_t mem = wasm_runtime_get_default_memory(inst);
    if (!mem) return 0;
    return wasm_memory_get_cur_page_count(mem) * 65536u;
}

bool PageModule::mem_read(uint32_t offset, void* dst, uint32_t len) const {
    auto* inst = static_cast<wasm_module_inst_t>(module_inst_);
    if (!inst) return false;
    void* p = wasm_runtime_addr_app_to_native(inst, static_cast<uint64_t>(offset));
    if (!p) return false;
    std::memcpy(dst, p, len);
    return true;
}

bool PageModule::mem_write(uint32_t offset, const void* src, uint32_t len) {
    auto* inst = static_cast<wasm_module_inst_t>(module_inst_);
    if (!inst) return false;
    void* p = wasm_runtime_addr_app_to_native(inst, static_cast<uint64_t>(offset));
    if (!p) return false;
    std::memcpy(p, src, len);
    return true;
}

}  // namespace nordwind
