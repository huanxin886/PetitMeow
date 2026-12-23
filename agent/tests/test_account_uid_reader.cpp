#include "petit/account_uid_reader.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "petit/json_lite.hpp"

namespace {

int g_failures = 0;

void expect_true(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failures;
    }
}

void expect_eq_str(const std::string& got, const std::string& want, const char* msg) {
    if (got != want) {
        std::cerr << "[FAIL] " << msg << " got='" << got << "' want='" << want << "'\n";
        ++g_failures;
    }
}

class StubOcr final : public petit::IOcrProvider {
public:
    std::vector<petit::OcrHit> hits;
    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect&) override {
        return hits;
    }
};

struct ScopedTempDir {
    std::filesystem::path path;

    explicit ScopedTempDir(const std::string& tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("petit_uid_salt_test_" + tag + "_" + std::to_string(stamp));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

bool is_64_lower_hex(const std::string& s) {
    if (s.size() != 64u) return false;
    for (char c : s) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!ok) return false;
    }
    return true;
}

int count_tmp_files(const std::filesystem::path& dir) {
    int n = 0;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.find(".tmp.") != std::string::npos) {
            ++n;
        }
    }
    return n;
}

std::string read_file_raw(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
}

} // namespace

int main() {
    // 1. 1280x720 基准右下角 ROI 像素级一致
    {
        petit::CoordMapper mapper(1280, 720);
        const auto roi = petit::AccountUidReader::uid_ocr_roi(mapper);
        expect_true(roi.x == 1040 && roi.y == 680 && roi.w == 240 && roi.h == 40,
                    "1280x720 uid_ocr_roi should match (1040,680,240,40)");
    }

    // 2. SHA-256 标准向量验证
    expect_eq_str(petit::AccountUidReader::sha256_hex(""),
                  "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
                  "sha256 empty");
    expect_eq_str(petit::AccountUidReader::sha256_hex("abc"),
                  "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
                  "sha256 abc");

    // 3. 严格 9 位 UID 识别与 #449/#731 截断/超长拦截
    {
        const auto ok1 = petit::AccountUidReader::extract_uid_from_texts({"UID: 123456789"});
        expect_true(ok1.has_value() && *ok1 == "123456789", "exact 9-digit UID");

        const auto ok2 = petit::AccountUidReader::extract_uid_from_texts({"ID：", "987654321"});
        expect_true(ok2.has_value() && *ok2 == "987654321", "split ID + 9-digit UID");

        const auto trunc6 = petit::AccountUidReader::extract_uid_from_texts({"UID: 123456"});
        expect_true(!trunc6.has_value(), "6-digit truncated UID must be rejected");

        const auto trunc8 = petit::AccountUidReader::extract_uid_from_texts({"UID: 12345678"});
        expect_true(!trunc8.has_value(), "8-digit truncated UID must be rejected");

        const auto noise10 = petit::AccountUidReader::extract_uid_from_texts({"UID: 1234567890"});
        expect_true(!noise10.has_value(), "10-digit noisy UID must be rejected");
    }

    // 4. 端到端隐私校验：输出 METRIC 仅含 acct_<16hex>，严禁泄露明文 UID
    {
        StubOcr ocr;
        ocr.hits = {
            petit::OcrHit{"UID:", petit::Rect{1050, 688, 50, 22}, 0.95},
            petit::OcrHit{"556677889", petit::Rect{1105, 688, 120, 22}, 0.96},
        };
        petit::CoordMapper mapper(1280, 720);
        petit::Image frame(1280, 720, 3);
        std::vector<std::string> logs;

        petit::TaskContext ctx{};
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

        const std::string salt = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
        const auto det = petit::AccountUidReader::detect_account_hash(ctx, frame.view(), salt);
        expect_true(det.status == petit::AccountUidStatus::Recognized, "status should be Recognized");
        expect_true(det.recognized, "should recognize valid 9-digit UID");
        expect_true(det.account_hash.rfind("acct_", 0) == 0 && det.account_hash.size() == 21,
                    "account_hash should be acct_<16hex>");

        petit::AccountUidReader::emit_account_metric(ctx, det);
        expect_true(logs.size() == 1, "should emit 1 metric line");
        if (!logs.empty()) {
            expect_true(logs[0].find("556677889") == std::string::npos,
                        "plaintext UID MUST NEVER appear in emitted metric");
            const std::string_view prefix = "@@PETIT:METRIC@@ ";
            auto parsed = petit::parse_json(logs[0].substr(prefix.size()));
            expect_true(parsed.ok() && parsed.value.is_object(), "valid metric JSON");
            if (parsed.ok()) {
                const auto* p_phase = parsed.value.find("phase");
                const auto* p_hash = parsed.value.find("account_hash");
                expect_eq_str(p_phase ? p_phase->as_string() : "", "account_uid", "phase");
                expect_eq_str(p_hash ? p_hash->as_string() : "", det.account_hash, "account_hash");
            }
        }
    }

    // 5. 三态区分：无 UID 标签（如子界面）静默不发 metric；截断/畸形标签发 unrecognized
    {
        StubOcr ocr;
        ocr.hits = {
            petit::OcrHit{"水生图鉴", petit::Rect{1060, 688, 100, 22}, 0.95},
        };
        petit::CoordMapper mapper(1280, 720);
        petit::Image frame(1280, 720, 3);
        std::vector<std::string> logs;
        petit::TaskContext ctx{};
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

        const std::string salt = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
        const auto no_label = petit::AccountUidReader::detect_account_hash(ctx, frame.view(), salt);
        expect_true(no_label.status == petit::AccountUidStatus::NoLabel, "sub-screen should be NoLabel");
        expect_true(!no_label.recognized, "NoLabel must not be recognized");
        petit::AccountUidReader::emit_account_metric(ctx, no_label);
        expect_true(logs.empty(), "NoLabel MUST NOT emit account_uid metric");

        ocr.hits = {
            petit::OcrHit{"UID:", petit::Rect{1050, 688, 50, 22}, 0.95},
            petit::OcrHit{"123456", petit::Rect{1105, 688, 90, 22}, 0.95},
        };
        const auto trunc = petit::AccountUidReader::detect_account_hash(ctx, frame.view(), salt);
        expect_true(trunc.status == petit::AccountUidStatus::MalformedOrTruncated,
                    "truncated 6-digit UID should be MalformedOrTruncated");
        expect_true(!trunc.recognized, "truncated UID must not be recognized");
        petit::AccountUidReader::emit_account_metric(ctx, trunc);
        expect_true(logs.size() == 1, "MalformedOrTruncated should emit unrecognized metric");
        if (!logs.empty()) {
            expect_true(logs[0].find("\"unrecognized\"") != std::string::npos,
                        "MalformedOrTruncated metric should carry unrecognized");
        }
    }

    // 6. account_salt.bin 原子写入：首次创建同步落盘 .bak、幂等重载、零残留临时文件
    {
        ScopedTempDir dir("create");
        const auto salt_path = dir.path / "nested" / "account_salt.bin";
        auto bak_path = salt_path;
        bak_path += ".bak";
        std::string err = "stale";
        const std::string s1 = petit::AccountUidReader::load_or_create_local_salt(salt_path, &err);
        expect_true(is_64_lower_hex(s1), "fresh salt must be 64 lowercase hex chars");
        expect_true(err.empty(), "successful salt creation must clear error_out");
        expect_eq_str(read_file_raw(salt_path), s1, "persisted salt file must match returned salt");
        expect_eq_str(read_file_raw(bak_path), s1, "fresh salt creation must atomically write matching .bak");
        expect_true(count_tmp_files(salt_path.parent_path()) == 0, "no leftover .tmp files after creation");

        const std::string s2 = petit::AccountUidReader::load_or_create_local_salt(salt_path, &err);
        expect_eq_str(s2, s1, "subsequent load must return identical salt");
        expect_true(err.empty(), "reload must keep error_out empty");
        expect_eq_str(petit::AccountUidReader::hash_uid_with_salt("123456789", s1),
                      petit::AccountUidReader::hash_uid_with_salt("123456789", s2),
                      "same UID must hash identically across reloads");
    }

    // 7. 已有合法盐值（含尾部换行）原样保留不被覆盖
    {
        ScopedTempDir dir("preserve");
        const auto salt_path = dir.path / "account_salt.bin";
        const std::string known = "abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789";
        {
            std::ofstream ofs(salt_path, std::ios::binary | std::ios::trunc);
            ofs << known << "\n";
        }
        const std::string loaded = petit::AccountUidReader::load_or_create_local_salt(salt_path);
        expect_eq_str(loaded, known, "existing valid salt with trailing newline must be preserved");
        expect_true(count_tmp_files(dir.path) == 0, "preserve path must not leave .tmp files");
    }

    // 8. 截断损坏或含 NUL 字节且无合法 .bak 时必须 fail-closed（保留现场、严禁生成新随机盐覆写导致旧账号失联）
    {
        ScopedTempDir dir("corrupt");
        const auto salt_path = dir.path / "account_salt.bin";
        {
            std::ofstream ofs(salt_path, std::ios::binary | std::ios::trunc);
            ofs << "short_trunc";
        }
        std::string err1;
        const std::string r1 = petit::AccountUidReader::load_or_create_local_salt(salt_path, &err1);
        expect_true(r1.empty(), "truncated salt without valid .bak must fail closed");
        expect_true(err1.find("corrupt") != std::string::npos, "corrupt fail-closed must report diagnostic reason");
        expect_eq_str(read_file_raw(salt_path), "short_trunc", "corrupt salt file must be preserved untouched");
        expect_true(count_tmp_files(dir.path) == 0, "corrupt fail-closed must leave zero .tmp files");

        // 模拟 64 字节全零/二进制损坏（且无合法 .bak）
        const std::string zeros(64, '\0');
        {
            std::ofstream ofs(salt_path, std::ios::binary | std::ios::trunc);
            ofs.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
        }
        std::string err2;
        const std::string r2 = petit::AccountUidReader::load_or_create_local_salt(salt_path, &err2);
        expect_true(r2.empty(), "NUL-corrupted salt without valid .bak must fail closed");
        expect_true(err2.find("corrupt") != std::string::npos, "NUL corrupt fail-closed must report diagnostic reason");
        expect_eq_str(read_file_raw(salt_path), zeros, "NUL-corrupted salt file must be preserved untouched");
        expect_true(count_tmp_files(dir.path) == 0, "NUL fail-closed must leave zero .tmp files");
    }

    // 9. 多线程并发首次初始化竞态：所有线程必须获得完全一致的盐值且零残留临时文件
    {
        ScopedTempDir dir("concurrent");
        const auto salt_path = dir.path / "account_salt.bin";
        constexpr int kThreads = 8;
        std::atomic<bool> go{false};
        std::vector<std::string> results(kThreads);
        std::vector<std::thread> workers;
        workers.reserve(kThreads);
        for (int i = 0; i < kThreads; ++i) {
            workers.emplace_back([&, i]() {
                while (!go.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                results[static_cast<std::size_t>(i)] =
                    petit::AccountUidReader::load_or_create_local_salt(salt_path);
            });
        }
        go.store(true, std::memory_order_release);
        for (auto& t : workers) {
            t.join();
        }

        const std::string on_disk = read_file_raw(salt_path);
        expect_true(is_64_lower_hex(on_disk), "concurrently created on-disk salt must be valid");
        for (int i = 0; i < kThreads; ++i) {
            expect_eq_str(results[static_cast<std::size_t>(i)], on_disk,
                          "every concurrent caller must receive the exact same persisted salt");
        }
        expect_true(count_tmp_files(dir.path) == 0, "concurrent creation must leave zero .tmp files");
    }

    // 10. 持久化失败（目标路径为目录）必须显式失败返回空串，严禁返回未落盘临时盐导致下次失联
    {
        ScopedTempDir dir("fail_closed");
        const auto dir_as_salt = dir.path / "account_salt_is_dir";
        std::error_code ec;
        std::filesystem::create_directories(dir_as_salt, ec);
        std::string dir_err;
        const std::string failed = petit::AccountUidReader::load_or_create_local_salt(dir_as_salt, &dir_err);
        expect_true(failed.empty(), "unwritable directory salt target must fail closed with empty string");
        expect_true(dir_err == "account_salt_target_is_directory", "directory target must report exact error code");
        expect_true(count_tmp_files(dir.path) == 0, "failed write must clean up temporary files");
    }

    // 11. 主盐文件截断损坏但存在合法 .bak 备份时，必须优先恢复 .bak 原盐并原子回写主文件
    {
        ScopedTempDir dir("bak_recover");
        const auto salt_path = dir.path / "account_salt.bin";
        auto bak_path = salt_path;
        bak_path += ".bak";
        const std::string original = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";
        {
            std::ofstream ofs(salt_path, std::ios::binary | std::ios::trunc);
            ofs << "bad";
        }
        {
            std::ofstream ofs(bak_path, std::ios::binary | std::ios::trunc);
            ofs << original;
        }
        const std::string restored = petit::AccountUidReader::load_or_create_local_salt(salt_path);
        expect_eq_str(restored, original, "corrupt primary must recover original salt from .bak");
        expect_eq_str(read_file_raw(salt_path), original, "recovered salt must be atomically restored to primary");
        expect_true(count_tmp_files(dir.path) == 0, ".bak recovery must leave zero .tmp files");
    }

    if (g_failures == 0) {
        std::cout << "[PASS] test_account_uid_reader (all checks passed)\n";
        return 0;
    }
    std::cerr << "[FAIL] test_account_uid_reader (" << g_failures << " failures)\n";
    return 1;
}
