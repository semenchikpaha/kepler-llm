// families.c — the supported model families, in one place.
//
// Keep this list short and honest. A line is added when a real checkpoint of
// that family has been loaded and checked; "experimental" is for a family
// that runs but has no golden test or no measured path yet. Adding a new
// checkpoint of an already-listed family must not need a code change (see
// kepler.json and the ONNX manifest).
#include "families.h"

#include <string.h>

static const KllmFamily families[] = {
    { "llm", "qwen35", "supported",
      "Qwen3.5 hybrid: gated delta net + attention, 0.8B/2B/4B",
      "chat MODEL.gguf, or kepler run MODEL.gguf" },
    { "llm", "qwen3", "experimental",
      "Dense Qwen3: all full-attention layers, no output gate; GPU/CPU/hybrid (e.g. 0.6B)",
      "chat --ctx 4096 MODEL.gguf (GPU, CPU or hybrid; f16 KV by default)" },
    { "llm", "qwen2", "experimental",
      "Dense Qwen2/Qwen2.5: all full-attention layers, q/k/v biases; GPU/CPU/hybrid (e.g. 0.5B Coder)",
      "chat --ctx 4096 MODEL.gguf (GPU, CPU or hybrid; f16 KV by default)" },
    { "llm", "gemma4", "experimental",
      "Gemma 4 text backbone (sliding/full attention, PLE) on the CPU path; "
      "E2B/E4B chat and tool calls checked, images via gemma4v, audio via gemma4a",
      "chat MODEL.gguf (CPU)" },
    { "tts", "vits", "supported",
      "VITS: MMS-TTS-RUS and ru_vits grapheme exports",
      "tools/tts_native DIR \"text\"" },
    { "tts", "silero", "supported",
      "Silero v5.6 Russian: four ONNX graphs + native stress/ё frontend (48 kHz)",
      "tools/tts_native DIR \"text\"" },
    { "asr", "gigaam", "supported",
      "GigaAM-v4 CTC and RNN-T with its 64-mel frontend",
      "tools/asr_native --model DIR FILE.wav" },
    { "vad", "gigaam-vad", "supported",
      "GigaAM-v4 VAD with the shared 64-mel frontend (10 s windows, 40 ms frame grid)",
      "tools/vad_probe --model DIR FILE.wav" },
    { "vad", "silero-vad", "supported",
      "Silero VAD v5 stateful ONNX (512-sample chunks, 32 ms probability grid)",
      "kepler voice pull silero-vad; tools/vad_probe --model DIR FILE.wav" },
    { "speaker", "campplus", "supported",
      "CAM++ speaker embeddings (Kaldi fbank 80-mel -> 192-d L2 vector)",
      "kepler voice pull speaker-campplus; speaker_embed() in libkepler" },
    { "vision", "qwen3vl", "supported",
      "CLIP tower + qwen3vl_merger projector (CPU or GPU)",
      "vision_probe DIR out.bin W H pattern; chat --mmproj DIR" },
    { "vision", "gemma4v", "experimental",
      "Gemma 4 vision tower + gemma4v projector (CPU; 3x3 patch pooling)",
      "vision_probe DIR out.bin W H pattern; chat --mmproj DIR" },
    { "audio", "gemma4a", "experimental",
      "Gemma 4 audio Conformer + gemma4a projector (CPU; 128-bin log-mel)",
      "audio_load/audio_encode + rt_feed_audio (library API; no CLI flag yet)" },
    { "perception", "yunet", "supported",
      "YuNet face detector (640x640 RGB -> cls/obj/bbox/kps grids; MIT)",
      "kepler vision pull yunet; perception_resolve(\"yunet\")" },
    { "perception", "sface", "supported",
      "SFace MobileFaceNet 112x112 RGB -> 128-d L2 embedding (Apache-2.0)",
      "kepler vision pull sface; perception_resolve(\"sface\")" },
    { "perception", "mediapipe-person", "experimental",
      "MediaPipe person detector 224x224 -> anchors/keypoints (Apache-2.0)",
      "kepler vision pull person; perception_resolve(\"mediapipe-person\")" },
    { "perception", "nanodet", "supported",
      "NanoDet-m 416x416 -> 80 COCO classes (Apache-2.0)",
      "kepler vision pull nanodet; perception_resolve(\"nanodet\")" },
};

int kllm_family_count(void) {
    return (int)(sizeof families / sizeof families[0]);
}

const KllmFamily *kllm_family_at(int i) {
    if (i < 0 || i >= kllm_family_count()) return NULL;
    return &families[i];
}

const KllmFamily *kllm_family_find(const char *kind, const char *name) {
    if (!kind || !name) return NULL;
    for (int i = 0; i < kllm_family_count(); i++)
        if (!strcmp(families[i].kind, kind) && !strcmp(families[i].name, name))
            return &families[i];
    return NULL;
}
