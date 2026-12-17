#include "petit/account_uid_reader.hpp"

#include <iostream>
#include <string>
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

    if (g_failures == 0) {
        std::cout << "[PASS] test_account_uid_reader (all checks passed)\n";
        return 0;
    }
    std::cerr << "[FAIL] test_account_uid_reader (" << g_failures << " failures)\n";
    return 1;
}
