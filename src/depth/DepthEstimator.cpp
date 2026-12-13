#include "depth/DepthEstimator.h"
#include "core/Logger.h"
#include "core/Timer.h"
#include "core/WindowEnumerator.h"
#include "pipeline/Dx11Device.h"

#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <cstring>

#if defined(ASYNCWARP_ENABLE_DEPTH_AI)
#include <onnxruntime_cxx_api.h>
#include <dml_provider_factory.h>
#endif

namespace asyncwarp {

uint16_t DepthEstimator::FloatToHalf(float value) noexcept {
    uint32_t f = 0;
    std::memcpy(&f, &value, sizeof(f));
    const uint32_t sign = (f >> 16) & 0x8000u;
    const uint32_t exp = (f >> 23) & 0xFFu;
    const uint32_t mant = f & 0x007FFFFFu;

    if (exp == 0xFFu) {
        return static_cast<uint16_t>(sign | 0x7C00u | (mant ? 1u : 0u));
    }
    if (exp == 0) {
        return static_cast<uint16_t>(sign);
    }
    const int newExp = static_cast<int>(exp) - 127 + 15;
    if (newExp >= 31) {
        return static_cast<uint16_t>(sign | 0x7C00u);
    }
    if (newExp <= 0) {
        if (newExp < -10) return static_cast<uint16_t>(sign);
        const uint32_t m = (mant | 0x00800000u) >> (1 - newExp + 13);
        return static_cast<uint16_t>(sign | m);
    }
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(newExp) << 10) | (mant >> 13));
}

namespace {

float HalfToFloat(uint16_t h) noexcept {
    const uint32_t sign = (h & 0x8000u) << 16;
    const uint32_t exp = (h >> 10) & 0x1Fu;
    const uint32_t mant = h & 0x03FFu;
    uint32_t f = 0;
    if (exp == 0) {
        if (mant == 0) {
            f = sign;
        } else {
            uint32_t e = 127 - 14;
            uint32_t m = mant;
            while ((m & 0x0400u) == 0) {
                m <<= 1;
                --e;
            }
            m &= 0x03FFu;
            f = sign | (e << 23) | (m << 13);
        }
    } else if (exp == 31) {
        f = sign | 0x7F800000u | (mant << 13);
    } else {
        f = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &f, sizeof(out));
    return out;
}

std::vector<float> ApplyBilateral3x3(const std::vector<float>& src, uint32_t w, uint32_t h) {
    std::vector<float> dst(src.size(), 0.0f);
    for (uint32_t y = 0; y < h; ++y) {
        const int yPrev = (y > 0) ? static_cast<int>(y) - 1 : 0;
        const int yNext = (y + 1 < h) ? static_cast<int>(y) + 1 : static_cast<int>(h) - 1;
        const float* r0 = src.data() + static_cast<size_t>(yPrev) * w;
        const float* r1 = src.data() + static_cast<size_t>(y) * w;
        const float* r2 = src.data() + static_cast<size_t>(yNext) * w;
        float* outRow = dst.data() + static_cast<size_t>(y) * w;

        for (uint32_t x = 0; x < w; ++x) {
            const uint32_t xPrev = (x > 0) ? x - 1 : 0;
            const uint32_t xNext = (x + 1 < w) ? x + 1 : w - 1;
            const float c = r1[x];
            float sum = c;
            float wSum = 1.0f;

            auto accum = [&](float v) noexcept {
                const float diff = v - c;
                const float weight = 1.0f / (1.0f + diff * diff * 180.0f);
                sum += v * weight;
                wSum += weight;
            };

            accum(r0[xPrev]); accum(r0[x]); accum(r0[xNext]);
            accum(r1[xPrev]);               accum(r1[xNext]);
            accum(r2[xPrev]); accum(r2[x]); accum(r2[xNext]);
            outRow[x] = sum / wSum;
        }
    }
    return dst;
}

} // namespace

struct DepthEstimator::Impl {
#if defined(ASYNCWARP_ENABLE_DEPTH_AI)
    Ort::Env env{ ORT_LOGGING_LEVEL_WARNING, "AsyncWarpDepth" };
    std::unique_ptr<Ort::Session> session;
    std::string inputName;
    std::string outputName;
    uint32_t inW = 336;
    uint32_t inH = 196;
    bool inputIsFp16 = true;
    bool outputIsFp16 = true;
    std::vector<Ort::Float16_t> inBufFp16;
    std::vector<float> inBufFp32;
#endif
};

DepthEstimator::DepthEstimator() = default;

DepthEstimator::~DepthEstimator() {
    Shutdown();
}

std::wstring DepthEstimator::ResolveModelPath(const std::wstring& overridePath) {
    if (!overridePath.empty() && GetFileAttributesW(overridePath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return overridePath;
    }

    const wchar_t* candidates[] = { L"depth_anything_v2_vits_dynamic.onnx", L"model_fp16.onnx", L"depth_anything_v2_vits.onnx" };
    wchar_t exePath[MAX_PATH]{};
    DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        std::wstring dir(exePath, len);
        size_t slash = dir.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            dir.resize(slash + 1);
            for (const wchar_t* name : candidates) {
                std::wstring p = dir + L"models\\" + name;
                if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
            }
        }
    }

    for (const wchar_t* name : candidates) {
        std::wstring p = std::wstring(L"models\\") + name;
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
    }

#ifdef ASYNCWARP_MODELS_DIR
    for (const wchar_t* name : candidates) {
        std::wstring p = std::wstring(ASYNCWARP_MODELS_DIR) + L"\\" + name;
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
    }
#endif

    return L"";
}

bool DepthEstimator::Initialize(uint32_t adapterIndex, const std::wstring& modelPathOverride) {
    DepthInitOptions opts{};
    return InitializeWithOptions(adapterIndex, modelPathOverride, opts);
}

bool DepthEstimator::InitializeWithOptions(
    uint32_t adapterIndex,
    const std::wstring& modelPathOverride,
    const DepthInitOptions& initOpts) {
    Shutdown();

#if !defined(ASYNCWARP_ENABLE_DEPTH_AI)
    m_status = "Disabled at compile time";
    (void)adapterIndex;
    (void)modelPathOverride;
    (void)initOpts;
    return false;
#else
    const std::wstring modelPath = ResolveModelPath(modelPathOverride);
    if (modelPath.empty()) {
        m_status = "Missing ONNX model (models/model_fp16.onnx) - fallback active";
        AW_LOG_WARN("DepthEstimator: %s", m_status.c_str());
        return false;
    }

    const auto adapters = Dx11Device::EnumerateAdapters();
    std::string adapterDesc = "unknown";
    for (const auto& a : adapters) {
        if (a.index == adapterIndex) {
            adapterDesc = a.nameUtf8 + " (" + std::to_string(a.dedicatedVramMB) + " MB, sw=" +
                          (a.isSoftware ? "yes" : "no") + ")";
            break;
        }
    }

    try {
        m_impl = std::make_unique<Impl>();
        Ort::SessionOptions opts;
        opts.SetExecutionMode(ORT_SEQUENTIAL);
        opts.DisableMemPattern();
        opts.SetGraphOptimizationLevel(ORT_ENABLE_ALL);
        if (initOpts.enableOrtProfiling) {
            opts.EnableProfiling(initOpts.profilePrefix.c_str());
        }
        if (initOpts.enableGraphCapture) {
            opts.AddConfigEntry("ep.dml.enable_graph_capture", "1");
        }
        if (initOpts.lockFreeDims) {
            const uint32_t w = (std::max)(56u, initOpts.targetW);
            const uint32_t h = (std::max)(56u, initOpts.targetH);
            const OrtApi& api = Ort::GetApi();
            const std::pair<const char*, int64_t> overrides[] = {
                { "batch_size", 1 }, { "batch", 1 }, { "N", 1 },
                { "num_channels", 3 }, { "channels", 3 }, { "C", 3 },
                { "height", static_cast<int64_t>(h) }, { "H", static_cast<int64_t>(h) },
                { "width", static_cast<int64_t>(w) }, { "W", static_cast<int64_t>(w) }
            };
            for (const auto& kv : overrides) {
                OrtStatus* st = api.AddFreeDimensionOverrideByName(opts, kv.first, kv.second);
                if (st) api.ReleaseStatus(st);
            }
        }

        OrtStatus* dmlStatus = OrtSessionOptionsAppendExecutionProvider_DML(opts, static_cast<int>(adapterIndex));
        if (dmlStatus != nullptr) {
            const char* msg = Ort::GetApi().GetErrorMessage(dmlStatus);
            m_status = std::string("DirectML EP init failed: ") + (msg ? msg : "unknown");
            Ort::GetApi().ReleaseStatus(dmlStatus);
            AW_LOG_WARN("DepthEstimator: %s", m_status.c_str());
            m_impl.reset();
            return false;
        }

        m_impl->session = std::make_unique<Ort::Session>(m_impl->env, modelPath.c_str(), opts);

        Ort::AllocatorWithDefaultOptions alloc;
        auto inNamePtr = m_impl->session->GetInputNameAllocated(0, alloc);
        auto outNamePtr = m_impl->session->GetOutputNameAllocated(0, alloc);
        m_impl->inputName = inNamePtr.get() ? inNamePtr.get() : "pixel_values";
        m_impl->outputName = outNamePtr.get() ? outNamePtr.get() : "predicted_depth";

        Ort::TypeInfo inTypeInfo = m_impl->session->GetInputTypeInfo(0);
        Ort::TypeInfo outTypeInfo = m_impl->session->GetOutputTypeInfo(0);
        auto inInfo = inTypeInfo.GetTensorTypeAndShapeInfo();
        auto outInfo = outTypeInfo.GetTensorTypeAndShapeInfo();
        const auto inType = inInfo.GetElementType();
        const auto outType = outInfo.GetElementType();
        m_impl->inputIsFp16 = (inType == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16);
        m_impl->outputIsFp16 = (outType == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16);

        const auto inShape = inInfo.GetShape();
        std::vector<const char*> symDims(inShape.size(), nullptr);
        if (!inShape.empty()) {
            inInfo.GetSymbolicDimensions(symDims.data(), symDims.size());
        }
        std::string symSummary;
        for (size_t di = 0; di < inShape.size(); ++di) {
            if (di > 0) symSummary += ",";
            symSummary += std::to_string(inShape[di]);
            if (symDims[di] && symDims[di][0] != '\0') {
                symSummary += std::string("(") + symDims[di] + ")";
            }
        }
        m_impl->inH = (inShape.size() >= 4 && inShape[2] > 0) ? static_cast<uint32_t>(inShape[2]) : initOpts.targetH;
        m_impl->inW = (inShape.size() >= 4 && inShape[3] > 0) ? static_cast<uint32_t>(inShape[3]) : initOpts.targetW;

        const size_t elemCount = static_cast<size_t>(3) * m_impl->inH * m_impl->inW;
        if (m_impl->inputIsFp16) {
            m_impl->inBufFp16.resize(elemCount);
        } else {
            m_impl->inBufFp32.resize(elemCount);
        }

        m_running.store(true, std::memory_order_release);
        m_ready.store(true, std::memory_order_release);
        m_worker = std::thread(&DepthEstimator::WorkerMain, this);

        char buf[160];
        snprintf(buf, sizeof(buf), "DML Ready (%ux%u, %s)",
                 m_impl->inW, m_impl->inH, m_impl->inputIsFp16 ? "FP16" : "FP32");
        m_status = buf;
        AW_LOG_INFO("DepthEstimator initialized: model=%s | DML adapter[%u]=%s | in=%s [%s] type=%s | out=%s type=%s | target=%ux%u | lockDims=%d graphCap=%d",
                    WindowEnumerator::WideToUtf8(modelPath).c_str(),
                    adapterIndex,
                    adapterDesc.c_str(),
                    m_impl->inputName.c_str(),
                    symSummary.c_str(),
                    m_impl->inputIsFp16 ? "FP16" : "FP32",
                    m_impl->outputName.c_str(),
                    m_impl->outputIsFp16 ? "FP16" : "FP32",
                    m_impl->inW, m_impl->inH,
                    initOpts.lockFreeDims ? 1 : 0,
                    initOpts.enableGraphCapture ? 1 : 0);
        return true;
    } catch (const Ort::Exception& ex) {
        m_status = std::string("ONNX init error: ") + ex.what();
        AW_LOG_WARN("DepthEstimator: %s", m_status.c_str());
        m_impl.reset();
        return false;
    } catch (...) {
        m_status = "ONNX init unknown exception";
        m_impl.reset();
        return false;
    }
#endif
}

void DepthEstimator::Shutdown() {
    m_ready.store(false, std::memory_order_release);
    if (m_running.exchange(false, std::memory_order_acq_rel)) {
        {
            std::lock_guard<std::mutex> lock(m_submitMutex);
            m_hasPendingInput = false;
        }
        m_submitCv.notify_all();
        if (m_worker.joinable()) {
            m_worker.join();
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_outputMutex);
        m_hasNewOutput = false;
        m_outR16F.clear();
        m_outFloat.clear();
        m_latestOutW = 0;
        m_latestOutH = 0;
    }
    m_emaDepth.clear();
    m_workerBusy.store(false);
    m_outW.store(0);
    m_outH.store(0);
    m_latestInferMs.store(0.0f);
    m_impl.reset();
}

std::string DepthEstimator::EndProfiling() {
#if defined(ASYNCWARP_ENABLE_DEPTH_AI)
    if (m_impl && m_impl->session) {
        Ort::AllocatorWithDefaultOptions alloc;
        auto filePtr = m_impl->session->EndProfilingAllocated(alloc);
        return filePtr.get() ? std::string(filePtr.get()) : std::string();
    }
#endif
    return {};
}

bool DepthEstimator::SubmitFrameNonBlocking(const uint8_t* bgraData, uint32_t width, uint32_t height, uint32_t rowPitch) {
    if (!m_ready.load(std::memory_order_acquire) || !bgraData || width == 0 || height == 0) {
        return false;
    }
    if (m_workerBusy.load(std::memory_order_acquire)) {
        return false;
    }

    std::unique_lock<std::mutex> lock(m_submitMutex, std::try_to_lock);
    if (!lock.owns_lock() || m_hasPendingInput) {
        return false;
    }

    m_pendingW = width;
    m_pendingH = height;
    m_pendingBgra.resize(static_cast<size_t>(width) * height * 4u);
    for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(m_pendingBgra.data() + static_cast<size_t>(y) * width * 4u,
                    bgraData + static_cast<size_t>(y) * rowPitch,
                    static_cast<size_t>(width) * 4u);
    }
    m_hasPendingInput = true;
    lock.unlock();
    m_submitCv.notify_one();
    return true;
}

bool DepthEstimator::TryConsumeLatestDepth(
    std::vector<uint16_t>& outR16F,
    std::vector<float>& outFloat,
    uint32_t& outW,
    uint32_t& outH,
    float& outInferMs) {

    std::unique_lock<std::mutex> lock(m_outputMutex, std::try_to_lock);
    if (!lock.owns_lock() || !m_hasNewOutput) {
        return false;
    }
    outR16F = m_outR16F;
    outFloat = m_outFloat;
    outW = m_latestOutW;
    outH = m_latestOutH;
    outInferMs = m_latestInferMs.load(std::memory_order_relaxed);
    m_hasNewOutput = false;
    return true;
}

void DepthEstimator::WorkerMain() {
    while (m_running.load(std::memory_order_acquire)) {
        std::vector<uint8_t> localBgra;
        uint32_t w = 0, h = 0;
        {
            std::unique_lock<std::mutex> lock(m_submitMutex);
            m_submitCv.wait(lock, [&]() {
                return !m_running.load(std::memory_order_acquire) || m_hasPendingInput;
            });
            if (!m_running.load(std::memory_order_acquire)) break;
            localBgra = std::move(m_pendingBgra);
            w = m_pendingW;
            h = m_pendingH;
            m_hasPendingInput = false;
        }

        m_workerBusy.store(true, std::memory_order_release);
        RunInferenceOnPending(localBgra, w, h);
        m_workerBusy.store(false, std::memory_order_release);
    }
}

bool DepthEstimator::InferSyncForTest(
    const uint8_t* bgraData,
    uint32_t width,
    uint32_t height,
    uint32_t rowPitch,
    std::vector<float>& outFloat,
    uint32_t& outW,
    uint32_t& outH,
    float& outInferMs) {

    if (!m_ready.load(std::memory_order_acquire) || !bgraData || width == 0 || height == 0) {
        return false;
    }
    std::vector<uint8_t> localBgra(static_cast<size_t>(width) * height * 4u);
    for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(localBgra.data() + static_cast<size_t>(y) * width * 4u,
                    bgraData + static_cast<size_t>(y) * rowPitch,
                    static_cast<size_t>(width) * 4u);
    }
    if (!RunInferenceOnPending(localBgra, width, height)) {
        return false;
    }
    std::vector<uint16_t> unused;
    return TryConsumeLatestDepth(unused, outFloat, outW, outH, outInferMs);
}

bool DepthEstimator::RunInferenceOnPending(const std::vector<uint8_t>& bgra, uint32_t w, uint32_t h) {
#if !defined(ASYNCWARP_ENABLE_DEPTH_AI)
    (void)bgra; (void)w; (void)h;
    return false;
#else
    if (!m_impl || !m_impl->session || w == 0 || h == 0) return false;

    const int64_t tStart = QpcNow();
    const uint32_t dstW = m_impl->inW;
    const uint32_t dstH = m_impl->inH;
    const size_t plane = static_cast<size_t>(dstW) * dstH;

    constexpr float kMean[3] = { 0.485f, 0.456f, 0.406f };
    constexpr float kInvStd[3] = { 1.0f / 0.229f, 1.0f / 0.224f, 1.0f / 0.225f };
    constexpr float kInv255 = 1.0f / 255.0f;

    for (uint32_t y = 0; y < dstH; ++y) {
        const uint32_t sy = (std::min)(h - 1, static_cast<uint32_t>((static_cast<double>(y) + 0.5) * h / dstH));
        const uint8_t* row = bgra.data() + static_cast<size_t>(sy) * w * 4u;
        for (uint32_t x = 0; x < dstW; ++x) {
            const uint32_t sx = (std::min)(w - 1, static_cast<uint32_t>((static_cast<double>(x) + 0.5) * w / dstW));
            const uint8_t* px = row + static_cast<size_t>(sx) * 4u;
            const float r = (static_cast<float>(px[2]) * kInv255 - kMean[0]) * kInvStd[0];
            const float g = (static_cast<float>(px[1]) * kInv255 - kMean[1]) * kInvStd[1];
            const float b = (static_cast<float>(px[0]) * kInv255 - kMean[2]) * kInvStd[2];
            const size_t idx = static_cast<size_t>(y) * dstW + x;
            if (m_impl->inputIsFp16) {
                m_impl->inBufFp16[idx] = Ort::Float16_t::FromBits(FloatToHalf(r));
                m_impl->inBufFp16[plane + idx] = Ort::Float16_t::FromBits(FloatToHalf(g));
                m_impl->inBufFp16[2 * plane + idx] = Ort::Float16_t::FromBits(FloatToHalf(b));
            } else {
                m_impl->inBufFp32[idx] = r;
                m_impl->inBufFp32[plane + idx] = g;
                m_impl->inBufFp32[2 * plane + idx] = b;
            }
        }
    }

    try {
        const int64_t tAfterPre = QpcNow();
        Ort::MemoryInfo memInfo = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        const int64_t inDims[4] = { 1, 3, static_cast<int64_t>(dstH), static_cast<int64_t>(dstW) };
        Ort::Value inTensor = m_impl->inputIsFp16
            ? Ort::Value::CreateTensor<Ort::Float16_t>(memInfo, m_impl->inBufFp16.data(), m_impl->inBufFp16.size(), inDims, 4)
            : Ort::Value::CreateTensor<float>(memInfo, m_impl->inBufFp32.data(), m_impl->inBufFp32.size(), inDims, 4);

        const char* inNames[] = { m_impl->inputName.c_str() };
        const char* outNames[] = { m_impl->outputName.c_str() };
        auto outputs = m_impl->session->Run(
            Ort::RunOptions{ nullptr }, inNames, &inTensor, 1, outNames, 1);
        const int64_t tAfterOrt = QpcNow();
        if (outputs.empty() || !outputs[0].IsTensor()) {
            return false;
        }

        auto outShape = outputs[0].GetTensorTypeAndShapeInfo().GetShape();
        const uint32_t outH = (outShape.size() >= 2) ? static_cast<uint32_t>(outShape[outShape.size() - 2]) : dstH;
        const uint32_t outW = (outShape.size() >= 1) ? static_cast<uint32_t>(outShape[outShape.size() - 1]) : dstW;
        const size_t total = static_cast<size_t>(outW) * outH;
        if (total == 0) return false;

        std::vector<float> raw(total, 0.0f);
        if (m_impl->outputIsFp16) {
            const auto* ptr = outputs[0].GetTensorData<Ort::Float16_t>();
            for (size_t i = 0; i < total; ++i) {
                float v = HalfToFloat(ptr[i].val);
                raw[i] = std::isfinite(v) ? v : 0.0f;
            }
        } else {
            const float* ptr = outputs[0].GetTensorData<float>();
            for (size_t i = 0; i < total; ++i) {
                raw[i] = std::isfinite(ptr[i]) ? ptr[i] : 0.0f;
            }
        }

        // Robust percentile normalization on 4x strided subsample -> relative inverse depth in [0.02, 1.0]
        std::vector<float> sorted;
        sorted.reserve(total / 4 + 1);
        for (size_t i = 0; i < total; i += 4) {
            sorted.push_back(raw[i]);
        }
        const size_t sCount = (std::max<size_t>)(1, sorted.size());
        const size_t loIdx = static_cast<size_t>(static_cast<double>(sCount) * 0.02);
        const size_t hiIdx = (std::min)(sCount - 1, static_cast<size_t>(static_cast<double>(sCount) * 0.98));
        std::nth_element(sorted.begin(), sorted.begin() + loIdx, sorted.end());
        const float dMin = sorted[loIdx];
        std::nth_element(sorted.begin() + loIdx, sorted.begin() + hiIdx, sorted.end());
        const float dMax = sorted[hiIdx];
        const float span = (std::max)(dMax - dMin, 1e-4f);

        for (size_t i = 0; i < total; ++i) {
            const float norm = std::clamp((raw[i] - dMin) / span, 0.0f, 1.0f);
            raw[i] = 0.02f + 0.98f * norm;
        }

        // Light bilateral spatial filter + temporal EMA smoothing
        std::vector<float> smooth = ApplyBilateral3x3(raw, outW, outH);
        if (m_emaDepth.size() == total) {
            for (size_t i = 0; i < total; ++i) {
                smooth[i] = std::clamp(m_emaDepth[i] * 0.25f + smooth[i] * 0.75f, 0.02f, 1.0f);
            }
        }
        m_emaDepth = smooth;

        std::vector<uint16_t> r16(total);
        for (size_t i = 0; i < total; ++i) {
            r16[i] = FloatToHalf(smooth[i]);
        }

        const int64_t tEnd = QpcNow();
        const float preMs = static_cast<float>(QpcToMs(tAfterPre - tStart));
        const float ortMs = static_cast<float>(QpcToMs(tAfterOrt - tAfterPre));
        const float postMs = static_cast<float>(QpcToMs(tEnd - tAfterOrt));
        const float inferMs = static_cast<float>(QpcToMs(tEnd - tStart));
        m_lastPhases = DepthPhaseTimings{ preMs, ortMs, postMs, inferMs };
        {
            std::lock_guard<std::mutex> lock(m_outputMutex);
            m_outR16F = std::move(r16);
            m_outFloat = std::move(smooth);
            m_latestOutW = outW;
            m_latestOutH = outH;
            m_hasNewOutput = true;
        }
        m_outW.store(outW, std::memory_order_relaxed);
        m_outH.store(outH, std::memory_order_relaxed);
        m_latestInferMs.store(inferMs, std::memory_order_relaxed);
        return true;
    } catch (const Ort::Exception& ex) {
        m_status = std::string("Inference error: ") + ex.what();
        AW_LOG_WARN("DepthEstimator: %s", m_status.c_str());
        return false;
    } catch (...) {
        return false;
    }
#endif
}

} // namespace asyncwarp
