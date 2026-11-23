#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace nordwind {

void nw_install_crash_handler();

// A loaded WebAssembly module plus its WAMR instance. Documents execute
// script by loading a JS engine compiled to wasm and handing it the page's
// source, so script execution stays inside the sandbox.
//
// WAMR builds a module's WASI context at instantiation time, so WASI argv and
// preopens must be supplied before the instance exists -- hence the split
// between load() and instantiate().
class WasmInstance {
  public:
    struct WasiConfig {
        std::vector<std::string> argv;
        std::vector<std::string> env;  // "KEY=VALUE"
        std::string preopen_dir;       // directory exposed to the module ("" = none)
    };

    static std::unique_ptr<WasmInstance> load(const std::string& bytes, std::string& err);
    static std::unique_ptr<WasmInstance> load_file(const std::string& path, std::string& err);

    // Brings up the WAMR runtime. Needed before registering native imports,
    // which in turn must happen before load() because WAMR resolves a module's
    // import table at load time.
    static bool init_runtime(std::string& err);

    ~WasmInstance();
    WasmInstance(const WasmInstance&) = delete;
    WasmInstance& operator=(const WasmInstance&) = delete;

    bool instantiate(const WasiConfig& wasi, std::string& err);
    bool instantiate(std::string& err) { return instantiate(WasiConfig{}, err); }
    bool instantiated() const { return module_inst_ != nullptr; }

    bool has_function(const char* name) const;

    // Calls an exported function with i32 arguments.
    bool call(const char* name, const std::vector<uint32_t>& args, uint32_t& result,
              std::string& err);

    // Runs the module's entry point (`_start` by default) as a WASI command:
    // `argv` becomes the module's argv, `preopen_dir` the only directory it may
    // read, and everything it writes to stdout/stderr is captured in `out`.
    bool run_wasi(const std::string& export_name, const std::vector<std::string>& argv,
                  const std::string& preopen_dir, std::string& out, std::string& err);

    // Calls an export that takes (const char* src, int len, const char* name, int name_len)
    // after copying the bytes into the guest heap (exported `malloc`/`free`).
    bool call_with_strings(const char* export_name, const std::string& src,
                           const std::string& name, uint32_t& result, std::string& err);

    void* raw() const { return module_inst_; }

    // Translates an app (guest) offset into a host pointer, or nullptr when the
    // offset is outside linear memory. Used to hand buffers across the boundary.
    void* mem_ptr(uint32_t offset) const;
    bool validate(uint32_t offset, uint32_t size) const;

  private:
    WasmInstance() = default;
    void cleanup();
    std::string bytes_;            // module bytes WAMR references directly
    void* module_ = nullptr;       // wasm_module_t
    void* module_inst_ = nullptr;  // wasm_module_inst_t
};

// A page-supplied WebAssembly module (`WebAssembly.instantiate`). Unlike
// WasmInstance above — which is how the engine's own JS host runs — this one is
// instantiated from bytes a page fetched, with its imports satisfied by a
// no-op stub (the only import wasm-bindgen modules need on this path is
// `__wbindgen_init_externref_table`).
class PageModule {
  public:
    // Instantiates `bytes`; `err` explains a load/instantiate failure.
    static std::unique_ptr<PageModule> load(const std::string& bytes, std::string& err);

    ~PageModule();
    PageModule(const PageModule&) = delete;
    PageModule& operator=(const PageModule&) = delete;

    bool has_function(const std::string& name) const;
    // Calls an export with up to 6 i32 arguments; returns the i32 result.
    bool call(const std::string& name, const uint32_t* args, int nargs, uint32_t& result,
              std::string& err);

    // Linear memory as the page's JS glue sees `memory.buffer`.
    uint32_t mem_size() const;
    bool mem_read(uint32_t offset, void* dst, uint32_t len) const;
    bool mem_write(uint32_t offset, const void* src, uint32_t len);

  private:
    PageModule() = default;
    std::string bytes_;
    void* module_ = nullptr;
    void* module_inst_ = nullptr;
};

}  // namespace nordwind
