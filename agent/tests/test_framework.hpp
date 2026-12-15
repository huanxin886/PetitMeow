#pragma once

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace petit::test {

struct TestCase {
    std::string name;
    std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> cases;
    return cases;
}

inline bool is_test_excluded_by_env(const std::string& name) {
    if (const char* ex = std::getenv("PETIT_TEST_EXCLUDE"); ex != nullptr && ex[0] != '\0') {
        return name == ex;
    }
    return false;
}

struct Registrar {
    Registrar(std::string name, std::function<void()> fn) {
        if (!is_test_excluded_by_env(name)) {
            registry().push_back({std::move(name), std::move(fn)});
        }
    }
};

class AssertionFailure : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

inline void fail(const char* file, int line, const std::string& msg) {
    std::ostringstream oss;
    oss << file << ":" << line << ": " << msg;
    throw AssertionFailure(oss.str());
}

// 运行期解析仓库 resource/ 子目录：优先读取 CTest 注入的环境变量，缺失时依次从工作目录与
// 可执行文件所在目录向上回溯探测，保证直接双击或 CLI 单跑 test_*.exe 仍可定位资源且不污染 ccache 宏。
inline std::filesystem::path resolve_repo_resource_dir(const char* env_key,
                                                       const char* subdir_name,
                                                       const char* sibling_env_key = nullptr) {
    namespace fs = std::filesystem;
    if (const char* env = std::getenv(env_key); env != nullptr && env[0] != '\0') {
        return fs::path(env);
    }
    if (sibling_env_key != nullptr) {
        if (const char* sib = std::getenv(sibling_env_key); sib != nullptr && sib[0] != '\0') {
            std::error_code ec;
            const fs::path sibling_cand = fs::path(sib).parent_path() / subdir_name;
            if (fs::is_directory(sibling_cand, ec)) {
                return sibling_cand;
            }
        }
    }

    std::vector<fs::path> probe_roots;
    std::error_code ec;
    if (const fs::path cwd = fs::current_path(ec); !ec && !cwd.empty()) {
        probe_roots.push_back(cwd);
    }
#if defined(_WIN32)
    // 通过 UCRT 标准 _get_pgmptr 获取可执行文件路径，避免引入 <windows.h> 污染测试宏命名空间。
    char* pgm = nullptr;
    if (_get_pgmptr(&pgm) == 0 && pgm != nullptr && pgm[0] != '\0') {
        probe_roots.push_back(fs::path(pgm).parent_path());
    }
#elif defined(__linux__)
    if (const fs::path exe = fs::read_symlink("/proc/self/exe", ec); !ec && !exe.empty()) {
        probe_roots.push_back(exe.parent_path());
    }
#endif

    for (const fs::path& start : probe_roots) {
        fs::path dir = start;
        for (int depth = 0; depth < 8 && !dir.empty(); ++depth) {
            const fs::path cand = dir / "resource" / subdir_name;
            if (fs::is_directory(cand, ec)) {
                return cand;
            }
            const fs::path parent = dir.parent_path();
            if (parent == dir) {
                break;
            }
            dir = parent;
        }
    }
    return fs::path("resource") / subdir_name;
}

inline const char* repo_resource_dir_cstr() {
    static const std::string cached =
        resolve_repo_resource_dir("PETIT_REPO_RESOURCE_DIR", "resource").string();
    return cached.c_str();
}

inline const char* repo_resource_1080p_dir_cstr() {
    static const std::string cached =
        resolve_repo_resource_dir("PETIT_REPO_RESOURCE_1080P_DIR", "resource_1080p", "PETIT_REPO_RESOURCE_DIR")
            .string();
    return cached.c_str();
}

} // namespace petit::test

#ifndef PETIT_REPO_RESOURCE_DIR
#define PETIT_REPO_RESOURCE_DIR (::petit::test::repo_resource_dir_cstr())
#endif

#ifndef PETIT_REPO_RESOURCE_1080P_DIR
#define PETIT_REPO_RESOURCE_1080P_DIR (::petit::test::repo_resource_1080p_dir_cstr())
#endif

#define PETIT_TEST(name)                                                              \
    static void petit_test_fn_##name();                                               \
    static ::petit::test::Registrar petit_test_reg_##name(#name, petit_test_fn_##name); \
    static void petit_test_fn_##name()

#define EXPECT_TRUE(cond)                                                             \
    do {                                                                              \
        if (!(cond)) {                                                                \
            ::petit::test::fail(__FILE__, __LINE__, std::string("EXPECT_TRUE failed: ") + #cond); \
        }                                                                             \
    } while (0)

#define EXPECT_FALSE(cond) EXPECT_TRUE(!(cond))

#define EXPECT_EQ(a, b)                                                               \
    do {                                                                              \
        const auto _va = (a);                                                         \
        const auto _vb = (b);                                                         \
        if (!(_va == _vb)) {                                                          \
            std::ostringstream _oss;                                                  \
            _oss << "EXPECT_EQ failed: " << #a << " vs " << #b;                       \
            ::petit::test::fail(__FILE__, __LINE__, _oss.str());                      \
        }                                                                             \
    } while (0)

#define EXPECT_NEAR(a, b, eps)                                                        \
    do {                                                                              \
        const double _va = static_cast<double>(a);                                    \
        const double _vb = static_cast<double>(b);                                    \
        const double _ve = static_cast<double>(eps);                                  \
        if (std::abs(_va - _vb) > _ve) {                                              \
            std::ostringstream _oss;                                                  \
            _oss << "EXPECT_NEAR failed: " << #a << "=" << _va                        \
                 << " vs " << #b << "=" << _vb << " (eps=" << _ve << ")";             \
            ::petit::test::fail(__FILE__, __LINE__, _oss.str());                      \
        }                                                                             \
    } while (0)
