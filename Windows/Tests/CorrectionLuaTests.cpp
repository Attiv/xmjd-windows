#include "../Native/Host/Correction/ContextualCorrection.h"

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

namespace {
namespace fs = std::filesystem;

struct lua_State;
using LuaContinuation = int (*)(lua_State*, int, std::intptr_t);

class Lua {
public:
    explicit Lua(const fs::path& path)
        : library_(LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        if (!library_) throw std::runtime_error("Cannot load pinned librime for Lua tests");
        try {
            close_ = function<void (*)(lua_State*)>("lua_close");
            load_ = function<int (*)(lua_State*, const char*, std::size_t, const char*, const char*)>("luaL_loadbufferx");
            call_ = function<int (*)(lua_State*, int, int, int, std::intptr_t, LuaContinuation)>("lua_pcallk");
            text_ = function<const char* (*)(lua_State*, int, std::size_t*)>("lua_tolstring");
            push_ = function<const char* (*)(lua_State*, const char*, std::size_t)>("lua_pushlstring");
            set_ = function<void (*)(lua_State*, const char*)>("lua_setglobal");
            const auto open = function<void (*)(lua_State*)>("luaL_openlibs");
            state_ = function<lua_State* (*)()>("luaL_newstate")();
            if (!state_) throw std::runtime_error("Cannot create Lua state");
            open(state_);
        } catch (...) {
            if (state_) close_(state_);
            FreeLibrary(library_);
            throw;
        }
    }
    ~Lua() { close_(state_); FreeLibrary(library_); }
    Lua(const Lua&) = delete;
    Lua& operator=(const Lua&) = delete;

    void setSource(const char* name, const fs::path& path) {
        const auto source = read(path);
        push_(state_, source.data(), source.size());
        set_(state_, name);
    }

    void run(const fs::path& path) {
        const auto source = read(path);
        const auto name = "@" + path.filename().string();
        if (load_(state_, source.data(), source.size(), name.c_str(), "t") ||
            call_(state_, 0, 0, 0, 0, nullptr)) {
            const auto error = text_(state_, -1, nullptr);
            throw std::runtime_error(error ? error : "Lua fixture failed");
        }
    }

private:
    static std::string read(const fs::path& path) {
        std::ifstream stream(path, std::ios::binary);
        if (!stream) throw std::runtime_error("Missing correction Lua test input");
        return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
    }
    template<typename F> F function(const char* name) {
        const auto address = GetProcAddress(library_, name);
        if (!address) throw std::runtime_error(std::string("Missing pinned Lua export: ") + name);
#pragma warning(suppress: 4191)
        return reinterpret_cast<F>(address);
    }

    HMODULE library_;
    lua_State* state_ = nullptr;
    void (*close_)(lua_State*){};
    int (*load_)(lua_State*, const char*, std::size_t, const char*, const char*){};
    int (*call_)(lua_State*, int, int, int, std::intptr_t, LuaContinuation){};
    const char* (*text_)(lua_State*, int, std::size_t*){};
    const char* (*push_)(lua_State*, const char*, std::size_t){};
    void (*set_)(lua_State*, const char*){};
};

void verifyWorker(const fs::path& resources) {
    xmjd::correction::Worker worker(resources);
    const auto score = [&](std::string pool) {
        return worker.submit("下雨了，你有没有", std::move(pool)).get();
    };
    const auto valid = score("msime2\t1\taabc\nL\t岱山\taabc\nC\t带伞\tabc");
    if (valid.find("\nC\t带伞\tabc\t") == std::string::npos ||
        !score("msime2\t1\taabc\nL\t岱山\taabc\nC\t带伞\txyz").empty() ||
        !score("msime2\t1\tgh\nL\t红\tgh\nC\t月\tg").empty())
        throw std::runtime_error("Worker did not enforce the exact one-key deletion rule");
    for (const std::string code : {"gy", "gyx", "gyxb", "gyxbv", "gyxbvo"}) {
        const auto kind = code.size() == 6 ? "L" : "M";
        const auto candidate = std::string("\n") + kind + "\t攻心\tgyxbvo";
        const auto result = score("msime2\t1\t" + code + "\nL\t工薪\t" + code + candidate);
        if (result.find(candidate + "\t") == std::string::npos)
            throw std::runtime_error("Worker rejected a valid hidden prefix or homocode");
    }
    if (!score("msime2\t1\tgy\nL\t工薪\tgy\nM\t攻心\tzzxbvo").empty() ||
        !score("msime2\t1\tgyxb\nL\t工薪\tgyxb\nM\t攻心\tgyxbvoo").empty())
        throw std::runtime_error("Worker accepted an unrelated or overlong completion");
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 3) return 2;
    try {
        const fs::path host = argv[1];
        const auto resources = host / L"Resources" / L"MSIME";
        Lua lua(host / L"rime.dll");
        lua.setSource("translator_source", resources / L"lua" / L"xmjd6_contextual_correction.lua");
        lua.setSource("ranker_source", resources / L"lua" / L"xmjd6_contextual_ranker.lua");
        lua.run(argv[2]);
        verifyWorker(resources);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
