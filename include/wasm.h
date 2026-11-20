#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace nordwind {

void nw_install_crash_handler();

// A loaded WebAssembly module plus its WAMR instance. The wasm3 backend was
// dropped: it segfaulted while running the QuickJS module. Documents execute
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

}  // namespace nordwind
