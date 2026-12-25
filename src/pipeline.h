#pragma once
// pipeline.h: YuE2 generation pipeline
//
// Turns one request into tracks: a symbolic plan, a semantic token stream,
// the acoustic flow matching solved from the AR prefix cache, and the VAE
// decode to 48 kHz stereo, for every song of the batch and every noise
// variation of a song.
//
// The modules come from a ModelStore: the AR half for the two token stages,
// the NAR half and the VAE for the synthesis, required per stage and
// released after it, so the store can keep one half in VRAM at a time. The
// KV cache belongs to the pipeline: the NAR reads the cache the AR decode
// left complete, end token included, so a generated song that fits one
// chunk never prefills, and the cache outlives both halves. It lives for
// one generate under the strict policy, so the GPU is empty between
// requests, and stays under --keep-loaded. The adapters of a request merge
// into the halves at load, a half under another adapter list being another
// module of the store.

#include "audio-resample.h"
#include "generate.h"
#include "model-store.h"
#include "nar.h"
#include "request.h"
#include "score-check.h"
#include "timer.h"
#include "torch-cpu-rng.h"
#include "vae-enc.h"
#include "vae.h"

#include <climits>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#define YUE2_SAMPLE_RATE 48000
#define YUE2_FRAME_RATE  25
#define YUE2_LATENT_DIM  64
#define YUE2_HOP         1920

// Longest supplied stream, 93 min: its audio as stereo 32-bit WAV fits an int
#define YUE2_MAX_FRAMES (INT_MAX / (YUE2_HOP * 2 * (int) sizeof(float)))

// VRAM and compatibility knobs. The store policy decides which half stays
// resident; max_seq and max_batch size the cache, which the pipeline owns
// and never evicts.
struct Yue2PipelineParams {
    int  max_seq    = 0;                  // 0 = model context, the whole 24576
    int  max_batch  = 1;                  // song batch limit, one KV set per song, two under guidance
    bool no_fa      = false;              // disable flash attention
    bool clamp_fp16 = false;              // clamp hidden states on sub-Ampere CUDA
    int  vae_core   = 512;                // VAE tile core frames
    int  vae_halo   = 16;                 // VAE tile halo frames

    const char * dump_dir     = nullptr;  // probe dumps of the first track for the cossim harness
    const char * adapters_dir = nullptr;  // the adapters requests can stack, none without it
};

struct Yue2Pipeline {
    ModelStore *              store = nullptr;   // borrowed, owned by the tool
    std::string               model_path;        // the backbone GGUF, both halves and the tokenizer
    std::string               vae_path;
    std::string               transcriber_path;  // the SheetSage2 GGUF, empty without one
    std::string               tokenizer_path;    // the audio tokenizer GGUF, empty without one
    Yue2PipelineParams        params;
    std::vector<AdapterEntry> adapters;          // the adapter directory, scanned at configure
    DebugDumper               dumper;

    // The cache, bound at configure to its config with the context override
    // and to the shared backend, held for the process lifetime
    Qw3lmKvCache kv;
    BackendPair  kv_backend;
    bool         configured = false;
};

struct Yue2Song {
    std::string        score;      // ABC of the plan, empty in off mode
    std::vector<int>   tokens;     // semantic stream, codec values
    std::vector<float> latents;    // acoustic latents, [T_lat, 64] time major
    std::vector<float> audio;      // planar stereo, [2, T_audio]
    int                T_audio;    // samples per channel
    int                T_lat;      // semantic frames
    bool               truncated;  // a stage hit its budget before its end token
};

// Parses the CSV interchange of a semantic stream
static bool pipeline_parse_tokens(const std::string & csv, std::vector<int> * out) {
    out->clear();
    const char * p = csv.c_str();
    while (*p) {
        while (*p == ',' || *p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') {
            p++;
        }
        if (!*p) {
            break;
        }
        char * end   = nullptr;
        long   value = strtol(p, &end, 10);
        if (end == p || value < 0 || value >= YUE2_CODEC_SIZE) {
            fprintf(stderr, "[Pipeline] FATAL: semantic token outside [0, %d)\n", YUE2_CODEC_SIZE);
            return false;
        }
        if (out->size() >= (size_t) YUE2_MAX_FRAMES) {
            fprintf(stderr, "[Pipeline] FATAL: semantic stream longer than %d frames\n", YUE2_MAX_FRAMES);
            return false;
        }
        out->push_back((int) value);
        p = end;
    }
    return !out->empty();
}

// Writes the CSV interchange of a semantic stream
static std::string pipeline_format_tokens(const std::vector<int> & tokens) {
    std::string csv;
    for (size_t i = 0; i < tokens.size(); i++) {
        csv += (i ? "," : "") + std::to_string(tokens[i]);
    }
    return csv;
}

// Record the paths and the knobs, load the tokenizer, read the backbone
// config the cache is sized from. No GPU module loads here, the first
// generate requires them and allocates the cache.
static bool pipeline_configure(Yue2Pipeline *             p,
                               const char *               model_path,
                               const char *               vae_path,
                               const Yue2PipelineParams & params) {
    p->model_path = model_path;
    p->vae_path   = vae_path;
    p->params     = params;
    debug_init(&p->dumper, params.dump_dir);
    if (params.no_fa) {
        fprintf(stderr, "[Pipeline] Flash attention disabled\n");
    }
    if (params.clamp_fp16) {
        fprintf(stderr, "[Pipeline] FP16 clamp enabled\n");
    }
    if (!store_bpe(p->store, model_path)) {
        return false;
    }
    if (params.adapters_dir) {
        p->adapters = adapter_scan(params.adapters_dir);
    }

    Qwen3LMConfig cfg;
    if (!qw3lm_read_config(model_path, &cfg)) {
        return false;
    }
    if (params.max_seq > 0) {
        cfg.max_seq_len = params.max_seq;
    }
    p->kv_backend = backend_init("KV");
    qw3lm_kv_init(&p->kv, cfg, p->kv_backend.backend);
    p->configured = true;
    return true;
}

static void pipeline_free(Yue2Pipeline * p) {
    if (!p->configured) {
        return;
    }
    qw3lm_kv_free(&p->kv);
    backend_release(p->kv_backend.backend, p->kv_backend.cpu_backend);
    p->configured = false;
}

// The adapters of a request resolved to their files, split by the half each
// changes. A zero strength leaves the halves as they are.
static bool pipeline_adapters(const Yue2Pipeline *      p,
                              const Yue2Request &       r,
                              std::vector<AdapterUse> * ar,
                              std::vector<AdapterUse> * nar) {
    for (const Yue2Adapter & a : r.adapters) {
        const AdapterEntry * e = adapter_find(p->adapters, a.name);
        if (!e) {
            fprintf(stderr, "[Pipeline] FATAL: adapter %s not found\n", a.name.c_str());
            return false;
        }
        if (a.scale == 0.0f) {
            continue;
        }
        if (e->halves & ADAPTER_AR) {
            ar->push_back({ e->path, a.scale });
        }
        if (e->halves & ADAPTER_NAR) {
            nar->push_back({ e->path, a.scale });
        }
    }
    return true;
}

// Require helpers: one place builds the store key of each module from the
// configured paths and the adapters of the request, and applies the runtime
// knobs after every require (idempotent on cache hits). The NAR bakes them
// into its graph at build time, the LM reads them at every forward.
static Qwen3LM * require_lm(Yue2Pipeline * p, const std::vector<AdapterUse> & adapters) {
    ModelKey  k = { MODEL_LM, p->model_path, adapters };
    Qwen3LM * m = store_require_lm(p->store, k);
    if (m) {
        m->use_flash_attn = m->use_flash_attn && !p->params.no_fa;
        m->clamp_fp16     = p->params.clamp_fp16;
    }
    return m;
}

static Yue2NAR * require_nar(Yue2Pipeline * p, const std::vector<AdapterUse> & adapters) {
    ModelKey  k = { MODEL_NAR, p->model_path, adapters };
    Yue2NAR * m = store_require_nar(p->store, k);
    if (m) {
        m->use_flash_attn = m->use_flash_attn && !p->params.no_fa;
        m->clamp_fp16     = p->params.clamp_fp16;
    }
    return m;
}

static VAEGGML * require_vae(Yue2Pipeline * p) {
    ModelKey k = { MODEL_VAE, p->vae_path, {} };
    return store_require_vae(p->store, k);
}

static VAEEncoder * require_vae_enc(Yue2Pipeline * p) {
    ModelKey k = { MODEL_VAE_ENC, p->vae_path, {} };
    return store_require_vae_enc(p->store, k);
}

// Latents [T_lat, 64] time major to 48 kHz planar stereo [2, T_audio]
static bool pipeline_decode(Yue2Pipeline *       p,
                            VAEGGML *            vae,
                            const float *        latents,
                            int                  T_lat,
                            std::vector<float> * audio,
                            int *                T_audio,
                            bool (*cancelled)(void *),
                            void * cancel_data) {
    int max_T_audio = T_lat * YUE2_HOP;
    audio->assign((size_t) 2 * max_T_audio, 0.0f);
    *T_audio = vae_ggml_decode_tiled(vae, latents, T_lat, audio->data(), max_T_audio, p->params.vae_core,
                                     p->params.vae_halo, cancelled, cancel_data);
    if (*T_audio < 0) {
        return false;
    }
    audio->resize((size_t) 2 * *T_audio);
    return true;
}

// A recording to its latents: planar stereo at any rate, each channel
// resampled to 48 kHz, through the VAE encoder; [T_lat, 64] time major
static bool pipeline_encode(Yue2Pipeline *       p,
                            const float *        planar,
                            int                  T,
                            int                  sr,
                            std::vector<float> * latents,
                            int *                T_lat) {
    int                T_audio = T;
    std::vector<float> channels[2];
    for (int c = 0; c < 2; c++) {
        if (sr == YUE2_SAMPLE_RATE) {
            channels[c].assign(planar + (size_t) c * T, planar + (size_t) (c + 1) * T);
            continue;
        }
        float * rs = audio_resample(planar + (size_t) c * T, T, sr, YUE2_SAMPLE_RATE, 1, &T_audio);
        if (!rs) {
            return false;
        }
        channels[c].assign(rs, rs + T_audio);
        free(rs);
    }
    std::vector<float> interleaved((size_t) 2 * T_audio);
    for (int t = 0; t < T_audio; t++) {
        interleaved[(size_t) 2 * t]     = channels[0][(size_t) t];
        interleaved[(size_t) 2 * t + 1] = channels[1][(size_t) t];
    }
    VAEEncoder * enc = require_vae_enc(p);
    if (!enc) {
        return false;
    }
    ModelHandle hold(p->store, enc);
    int         max_T_lat = T_audio / YUE2_HOP + 1;
    latents->assign((size_t) max_T_lat * YUE2_LATENT_DIM, 0.0f);
    *T_lat = vae_enc_encode_tiled(enc, interleaved.data(), T_audio, latents->data(), max_T_lat, p->params.vae_core,
                                  p->params.vae_halo);
    if (*T_lat < 0) {
        return false;
    }
    latents->resize((size_t) *T_lat * YUE2_LATENT_DIM);
    return true;
}

static AudioTokenizer * require_atok(Yue2Pipeline * p) {
    ModelKey         k = { MODEL_ATOK, p->tokenizer_path, {} };
    AudioTokenizer * m = store_require_atok(p->store, k);
    if (m) {
        m->use_flash_attn = m->use_flash_attn && !p->params.no_fa;
    }
    return m;
}

static SheetSage2 * require_ss2(Yue2Pipeline * p) {
    ModelKey     k = { MODEL_SS2, p->transcriber_path, {} };
    SheetSage2 * m = store_require_ss2(p->store, k);
    if (m) {
        m->use_flash_attn = m->use_flash_attn && !p->params.no_fa;
    }
    return m;
}

// A recording to its ABC score, the chord symbols dropped when only the
// melody is wanted. The transcriber holds the GPU for the call and steps
// aside after it like the other stages.
static bool pipeline_transcribe(Yue2Pipeline * p,
                                const float *  audio,
                                int            n_samples,
                                bool           melody_only,
                                std::string *  abc,
                                std::string *  error) {
    SheetSage2 * m = require_ss2(p);
    if (!m) {
        *error = "transcriber unavailable";
        return false;
    }
    ModelHandle hold(p->store, m);
    return ss2_transcribe(m, audio, n_samples, melody_only, abc, error, &p->dumper);
}

// A recording to its semantic codes, the stream a replay renders. The
// tokenizer holds the GPU for the call and steps aside after it.
static bool pipeline_tokenize(Yue2Pipeline *     p,
                              const float *      audio,
                              int                n_samples,
                              std::vector<int> * codes,
                              std::string *      error) {
    AudioTokenizer * m = require_atok(p);
    if (!m) {
        *error = "audio tokenizer unavailable";
        return false;
    }
    ModelHandle hold(p->store, m);
    if (!atok_tokenize(m, audio, n_samples, codes, &p->dumper)) {
        *error = "tokenization failed";
        return false;
    }
    return true;
}

// The cache of one generate: the stages grow it to the sets they need, a
// replay to the one set its prefill fills. Freed on every exit under the
// strict policy, kept under the other.
struct KvScope {
    Yue2Pipeline * p;

    ~KvScope() {
        if (store_policy(p->store) == EVICT_STRICT) {
            qw3lm_kv_free(&p->kv);
        }
    }
};

// The codes of a continuation: the section [source_start, source_end) of
// the source stream opens the song, the AR writes on behind the prompt and
// it until the requested length or its end token. The whole song is then
// rendered like a generated one, the section included.
static bool pipeline_continue_codes(Yue2Pipeline *           p,
                                    Qwen3LM *                lm,
                                    const Yue2Request &      r,
                                    const std::vector<int> & prompt,
                                    const std::vector<int> * negative,
                                    float                    guidance,
                                    Yue2Generation *         codes,
                                    std::string *            error,
                                    bool (*cancelled)(void *),
                                    void * cancel_data) {
    std::vector<int> values;
    if (!pipeline_parse_tokens(r.source_tokens, &values)) {
        return false;
    }
    const int T_src = (int) values.size();
    const int a     = std::clamp((int) lroundf(r.source_start * YUE2_FRAME_RATE), 0, T_src);
    const int b     = r.source_end < 0.0f ? T_src : std::clamp((int) lroundf(r.source_end * YUE2_FRAME_RATE), 0, T_src);
    if (b <= a) {
        yue2_fail(error, "[Continue]", "empty source section %.2f s .. %.2f s", (double) r.source_start,
                  (double) r.source_end);
        return false;
    }

    // The requested length counts the section, the stage keeps its own cap
    Yue2Sampling sampling = r.semantic_sampling;
    int          budget   = sampling.max_tokens - (b - a);
    if (r.duration > 0.0f) {
        budget = std::min(budget, (int) (r.duration * (float) YUE2_FRAME_RATE) - (b - a));
    }
    if (budget < 1) {
        yue2_fail(error, "[Continue]", "nothing left to write after the %d frames of the section", b - a);
        return false;
    }
    sampling.max_tokens = budget;
    sampling.min_tokens = std::min(sampling.min_tokens, budget);
    fprintf(stderr, "[Continue] Source %d frames, section [%d, %d), budget %d\n", T_src, a, b, budget);

    std::vector<int> section((size_t) (b - a));
    for (int f = a; f < b; f++) {
        section[(size_t) (f - a)] = values[(size_t) f] + YUE2_CODEC_OFFSET;
    }
    std::vector<std::vector<int>> prefixes(1, prompt), negatives;
    prefixes[0].insert(prefixes[0].end(), section.begin(), section.end());
    if (negative) {
        negatives.assign(1, *negative);
        negatives[0].insert(negatives[0].end(), section.begin(), section.end());
    }
    std::vector<Yue2Generation> drawn;
    if (!yue2_generate(lm, &p->kv, prefixes, negatives, guidance, sampling, r.lm_seed, YUE2_PHASE_SEMANTIC, &drawn,
                       error, cancelled, cancel_data)) {
        return false;
    }
    codes->tokens = section;
    codes->tokens.insert(codes->tokens.end(), drawn[0].tokens.begin(), drawn[0].tokens.end());
    codes->truncated = drawn[0].truncated;
    return true;
}

// Renders lm_batch_size songs times synth_batch_size variations, song-major:
// track song * M + variation. Song i draws its tokens with lm_seed + i in
// KV set i, variation j draws its noise with seed + j, and the M variations
// of a song solve in one NAR graph over the set the AR left complete. With
// source_tokens, the song opens on the section of the source the request
// names and the AR writes on from it.
static bool pipeline_generate(Yue2Pipeline *          p,
                              const Yue2Request &     r,
                              std::vector<Yue2Song> * songs,
                              std::string *           error,
                              bool (*cancelled)(void *) = nullptr,
                              void * cancel_data        = nullptr) {
    Timer   total_timer;
    Yue2Cot cot;
    if (!yue2_cot_parse(r.cot, &cot)) {
        fprintf(stderr, "[Pipeline] FATAL: cot must be full, melody or off\n");
        return false;
    }
    if (r.steps < 1 || r.lm_batch_size < 1 || r.synth_batch_size < 1) {
        fprintf(stderr, "[Pipeline] FATAL: steps and batch sizes must be positive\n");
        return false;
    }
    if (!yue2_sampling_valid(r.abc_sampling, "abc") || !yue2_sampling_valid(r.semantic_sampling, "semantic")) {
        return false;
    }
    if (r.plan_retries < 0 || r.plan_retries > 8) {
        fprintf(stderr, "[Pipeline] FATAL: plan_retries must be between 0 and 8\n");
        return false;
    }
    std::vector<AdapterUse> ar_adapters, nar_adapters;
    if (!pipeline_adapters(p, r, &ar_adapters, &nar_adapters)) {
        return false;
    }

    KvScope kv_scope = { p };

    BPETokenizer * tok    = store_bpe(p->store, p->model_path.c_str());
    auto           encode = [tok](const std::string & text) {
        return bpe_encode(tok, text);
    };

    // A supplied stream is replayed, a source section is continued; either
    // is one song, the batch counter has nothing to draw
    bool replay    = !r.semantic_tokens.empty();
    bool continued = !r.source_tokens.empty();
    if (replay && continued) {
        fprintf(stderr, "[Pipeline] FATAL: semantic_tokens and source_tokens are exclusive\n");
        return false;
    }
    if ((replay || continued) && r.lm_batch_size > 1) {
        fprintf(stderr, "[Pipeline] Supplied stream: lm_batch_size ignored\n");
    }
    const int B = replay || continued ? 1 : r.lm_batch_size;
    const int M = r.synth_batch_size;

    // A supplied stream with no score renders without one, whatever the
    // mode: a score planned now is not the one the codes follow
    if ((replay || continued) && r.abc.empty()) {
        cot = YUE2_COT_OFF;
    }

    // Score per song: supplied by the caller, planned by the model, or absent
    std::vector<std::vector<int>> abc_ids(B);
    std::vector<std::string>      scores(B);
    std::vector<bool>             truncated(B, false);
    bool                          has_score = cot != YUE2_COT_OFF;
    bool                          planned   = has_score && r.abc.empty();

    // The AR half holds the GPU for the plan and the semantic stage, then
    // steps aside for the synthesis
    std::optional<ModelHandle> lm_hold;
    Qwen3LM *                  lm = nullptr;
    if (planned || !replay) {
        lm = require_lm(p, ar_adapters);
        if (!lm) {
            return false;
        }
        lm_hold.emplace(p->store, lm);
    }
    if (has_score && !r.abc.empty()) {
        abc_ids.assign(B, encode(r.abc));
        scores.assign(B, r.abc);
    } else if (has_score) {
        std::vector<int>            open = yue2_build_prompt_ids(encode, cot, r.style, r.lyrics, nullptr);
        std::vector<Yue2Generation> plans;
        if (!yue2_generate(lm, &p->kv, std::vector<std::vector<int>>(B, open), {}, 1.0f, r.abc_sampling, r.lm_seed,
                           YUE2_PHASE_ABC, &plans, error, cancelled, cancel_data)) {
            return false;
        }
        for (int i = 0; i < B; i++) {
            abc_ids[i]   = plans[i].tokens;
            scores[i]    = bpe_decode(tok, abc_ids[i]);
            truncated[i] = plans[i].truncated;
            // a plan nothing can be sung from is planned again on seeds no
            // other song of the batch draws, and stops the song before the
            // long stage once the retries are spent
            std::string problem = yue2_score_problem(scores[i]);
            for (int attempt = 1; !problem.empty() && attempt <= r.plan_retries; attempt++) {
                const int64_t seed = r.lm_seed + i + (int64_t) attempt * B;
                fprintf(stderr,
                        "[Pipeline] score of song %d cannot be sung: %s; planning it again with lm_seed %lld "
                        "(%d of %d)\n",
                        i + 1, problem.c_str(), (long long) seed, attempt, r.plan_retries);
                std::vector<Yue2Generation> again;
                if (!yue2_generate(lm, &p->kv, { open }, {}, 1.0f, r.abc_sampling, seed, YUE2_PHASE_ABC, &again,
                                   cancelled, cancel_data)) {
                    return false;
                }
                abc_ids[i]   = again[0].tokens;
                scores[i]    = bpe_decode(tok, abc_ids[i]);
                truncated[i] = again[0].truncated;
                problem      = yue2_score_problem(scores[i]);
            }
            if (!problem.empty()) {
                // A plan the model simply would not give a header is salvaged by
                // writing the trained defaults in, rather than thrown away once
                // the retries are spent; a plan wrong in other ways still fails.
                std::string repaired = yue2_score_fill_header(scores[i]);
                if (repaired != scores[i]) {
                    // with the header filled in, what is still wrong is the reason, not the header
                    std::string left = yue2_score_problem(repaired);
                    if (left.empty()) {
                        fprintf(stderr,
                                "[Pipeline] score of song %d had no usable header; filled in M:/L:/K: defaults and keeping it\n",
                                i + 1);
                        scores[i]  = repaired;
                        abc_ids[i] = bpe_encode(tok, repaired);
                    }
                    problem = left;
                }
            }
            if (!problem.empty()) {
                fprintf(stderr, "[Pipeline] score of song %d as written:\n%s\n", i + 1,
                        yue2_score_excerpt(scores[i], 800).c_str());
                fprintf(stderr, "[Pipeline] FATAL: the score the model wrote for song %d cannot be sung: %s. %s\n",
                        i + 1, problem.c_str(),
                        r.adapters.empty() ? "Draw another seed."
                                           : "Adapters past their limits on the score half do this: lower their "
                                             "strengths or draw another seed.");
                return false;
            }
        }
    }

    std::vector<std::vector<int>> prefixes(B);
    for (int i = 0; i < B; i++) {
        prefixes[i] = yue2_build_prompt_ids(encode, cot, r.style, r.lyrics, has_score ? &abc_ids[i] : nullptr);
    }
    fprintf(stderr, "[Prompt] cot=%s, songs=%d, variations=%d, %zu tracks\n", has_score ? r.cot.c_str() : "off", B, M,
            (size_t) B * M);

    float                         guidance = r.cfg_scale < 0.0f ? yue2_default_guidance(cot) : r.cfg_scale;
    std::vector<std::vector<int>> negatives;
    if (guidance != 1.0f) {
        negatives.resize(B);
        for (int i = 0; i < B; i++) {
            negatives[i] = yue2_build_negative_ids(encode, cot, has_score ? &abc_ids[i] : nullptr);
        }
    }

    std::vector<Yue2Generation> codes(B);
    if (replay) {
        std::vector<int> values;
        if (!pipeline_parse_tokens(r.semantic_tokens, &values)) {
            return false;
        }
        codes[0].tokens.reserve(values.size());
        for (size_t i = 0; i < values.size(); i++) {
            codes[0].tokens.push_back(values[i] + YUE2_CODEC_OFFSET);
        }
        codes[0].truncated = false;
        fprintf(stderr, "[Pipeline] Replay: %zu frames supplied\n", codes[0].tokens.size());
    } else if (continued) {
        if (!pipeline_continue_codes(p, lm, r, prefixes[0], negatives.empty() ? nullptr : &negatives[0], guidance,
                                     &codes[0], error, cancelled, cancel_data)) {
            return false;
        }
    } else {
        // The requested length caps the budget of the stage, never raises it
        Yue2Sampling semantic = r.semantic_sampling;
        int          budget   = (int) (r.duration * (float) YUE2_FRAME_RATE);
        if (budget > 0 && budget < semantic.max_tokens) {
            fprintf(stderr, "[AR] Frame budget clamped to %d by the requested duration (%.1f s)\n", budget,
                    (double) r.duration);
            semantic.max_tokens = budget;
            if (semantic.min_tokens > semantic.max_tokens) {
                semantic.min_tokens = semantic.max_tokens;
            }
        }
        if (!yue2_generate(lm, &p->kv, prefixes, negatives, guidance, semantic, r.lm_seed, YUE2_PHASE_SEMANTIC, &codes,
                           error, cancelled, cancel_data)) {
            return false;
        }
    }

    // Acoustic chunks: the context holds the prefix, the codes of the chunk
    // and their latent block twice over, once as tokens and once as frames
    const int context = p->kv.cfg.max_seq_len;
    int       row0, rows;
    yue2_phase_rows(YUE2_PHASE_SEMANTIC, &row0, &rows);
    std::vector<float> probe((size_t) rows);
    std::vector<int>   chunk_sizes(B);

    songs->assign((size_t) B * M, {});
    for (int i = 0; i < B; i++) {
        int T_lat = (int) codes[i].tokens.size();
        if (T_lat < 1) {
            yue2_fail(error, "[Pipeline]", "empty semantic stream");
            return false;
        }
        chunk_sizes[i] = (context - (int) prefixes[i].size() - 3) / 2;
        if (chunk_sizes[i] < 1) {
            yue2_fail(error, "[Pipeline]", "prefix %zu leaves no acoustic context in %d", prefixes[i].size(), context);
            return false;
        }
        for (int j = 0; j < M; j++) {
            Yue2Song & song = (*songs)[(size_t) i * M + j];
            song.score      = scores[i];
            song.T_lat      = T_lat;
            song.truncated  = truncated[i] || codes[i].truncated;
            song.tokens.reserve(codes[i].tokens.size());
            for (size_t k = 0; k < codes[i].tokens.size(); k++) {
                song.tokens.push_back(codes[i].tokens[k] - YUE2_CODEC_OFFSET);
            }
            // The noise of a variation is drawn once for the whole song, each
            // chunk taking its view
            song.latents.assign((size_t) T_lat * YUE2_LATENT_DIM, 0.0f);
            torch_cpu_randn((uint64_t) (r.seed + j), song.latents.data(), (int64_t) song.latents.size());
        }
    }

    // A generated song spanning several chunks has its first one sealed while
    // the AR half still holds the GPU: the set carries the whole stream, the
    // end token takes the row that closes the chunk
    if (!replay) {
        for (int i = 0; i < B; i++) {
            if ((int) codes[i].tokens.size() > chunk_sizes[i]) {
                int end = YUE2_MUSIC_END;
                qw3lm_kv_trim(&p->kv, i, (int) prefixes[i].size() + chunk_sizes[i]);
                qw3lm_forward(lm, &p->kv, &end, 1, i, probe.data(), row0, rows);
            }
        }
    }
    lm_hold.reset();

    std::vector<float> block;
    DebugDumper        quiet;
    debug_init(&quiet, nullptr);

    // The NAR stays resident across songs and chunks, and steps aside for
    // the prefill of a chunk
    std::optional<ModelHandle> nar_hold;
    Yue2NAR *                  nar = nullptr;
    if (!qw3lm_kv_sets(&p->kv, 1)) {
        return false;
    }
    for (int i = 0; i < B; i++) {
        const int prefix_len = (int) prefixes[i].size();
        const int chunk_size = chunk_sizes[i];
        const int T_lat      = (int) codes[i].tokens.size();
        int       chunks     = (T_lat + chunk_size - 1) / chunk_size;
        fprintf(stderr, "[NAR] Song %d: %d frames (%.1f s), prefix %d, %d chunk%s of %d, %d variation%s\n", i, T_lat,
                (float) T_lat / (float) YUE2_FRAME_RATE, prefix_len, chunks, chunks > 1 ? "s" : "", chunk_size, M,
                M > 1 ? "s" : "");
        for (int start = 0; start < T_lat; start += chunk_size) {
            Timer chunk_timer;
            int   frames = T_lat - start < chunk_size ? T_lat - start : chunk_size;
            int   ar_len = prefix_len + frames + 1;

            // The chunk sequence is the prefix, the codes of the chunk and the
            // end token. Its head already sits in the set, the whole prefix
            // from the second chunk on and the sealed sequence of a generated
            // song for the first one, so only the tail is forwarded and its
            // logits go nowhere.
            std::vector<int> sequence = prefixes[i];
            sequence.insert(sequence.end(), codes[i].tokens.begin() + start, codes[i].tokens.begin() + start + frames);
            sequence.push_back(YUE2_MUSIC_END);
            const int kept = start > 0 ? prefix_len : (replay ? 0 : ar_len);
            if (kept < ar_len) {
                nar_hold.reset();
                nar                = nullptr;
                Qwen3LM * lm_chunk = require_lm(p, ar_adapters);
                if (!lm_chunk) {
                    return false;
                }
                ModelHandle lm_chunk_hold(p->store, lm_chunk);
                qw3lm_kv_trim(&p->kv, i, kept);
                qw3lm_forward(lm_chunk, &p->kv, sequence.data() + kept, ar_len - kept, i, probe.data(), row0, rows);
            }
            if (!nar) {
                nar = require_nar(p, nar_adapters);
                if (!nar) {
                    return false;
                }
                nar_hold.emplace(p->store, nar);
            }

            // The first chunk of the first song feeds the cossim harness: the
            // sequence the latent block attends to, then the solver probes
            const DebugDumper * dbg = i == 0 && start == 0 ? &p->dumper : &quiet;
            if (dbg->enabled) {
                std::vector<float> ids = debug_ids(sequence);
                debug_dump_1d(dbg, "ar_ids", ids.data(), (int) ids.size());
            }

            // The M variations of the chunk solve side by side
            size_t span = (size_t) frames * YUE2_LATENT_DIM;
            block.resize(span * M);
            for (int j = 0; j < M; j++) {
                memcpy(block.data() + span * j,
                       (*songs)[(size_t) i * M + j].latents.data() + (size_t) start * YUE2_LATENT_DIM,
                       span * sizeof(float));
            }
            if (!nar_solve(nar, &p->kv, block.data(), frames, M, ar_len, i, r.steps, dbg, cancelled, cancel_data)) {
                return false;
            }
            for (int j = 0; j < M; j++) {
                memcpy((*songs)[(size_t) i * M + j].latents.data() + (size_t) start * YUE2_LATENT_DIM,
                       block.data() + span * j, span * sizeof(float));
            }
            fprintf(stderr, "[NAR] Song %d chunk %d/%d: %d frames, cache %d rows, %d forwarded, %.1f s\n", i,
                    start / chunk_size + 1, chunks, frames, ar_len, ar_len - kept, chunk_timer.ms() / 1000.0);
        }
    }

    nar_hold.reset();
    VAEGGML * vae = require_vae(p);
    if (!vae) {
        return false;
    }
    ModelHandle vae_hold(p->store, vae);
    for (size_t t = 0; t < songs->size(); t++) {
        Yue2Song & song = (*songs)[t];
        fprintf(stderr, "[VAE] Track %zu/%zu: song %zu variation %zu\n", t + 1, songs->size(), t / M, t % M);
        if (!pipeline_decode(p, vae, song.latents.data(), song.T_lat, &song.audio, &song.T_audio, cancelled,
                             cancel_data)) {
            return false;
        }
        if (t == 0 && p->dumper.enabled) {
            // Interleaved [T_audio, 2] like the torch reference dump
            std::vector<float> interleaved((size_t) 2 * song.T_audio);
            for (int k = 0; k < song.T_audio; k++) {
                interleaved[(size_t) 2 * k]     = song.audio[(size_t) k];
                interleaved[(size_t) 2 * k + 1] = song.audio[(size_t) song.T_audio + k];
            }
            debug_dump_2d(&p->dumper, "vae_audio", interleaved.data(), song.T_audio, 2);
        }
    }

    float seconds = 0.0f;
    for (size_t t = 0; t < songs->size(); t++) {
        seconds += (float) (*songs)[t].T_audio / (float) YUE2_SAMPLE_RATE;
    }
    fprintf(stderr, "[Pipeline] Done: %zu tracks, %.1f s of audio in %.1f s (%.1fx realtime)\n", songs->size(), seconds,
            total_timer.ms() / 1000.0, seconds / (float) (total_timer.ms() / 1000.0));
    return true;
}
