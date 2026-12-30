// Recommended models: the short list at the top of "Find a model". Data only, so it is easy to update.
//
// Checked: 2026-12-29, against each repo's file list and model card on huggingface.co.
// To update: edit the entries, check every fact again on Hugging Face, and change the date above.
//
//   repo          the Hugging Face repo with the GGUF files: the model's own maker or ggml-org, no repacks
//   name, about   what people read: a short name and one plain line
//   file          the suggested version, as the quant label Astrala shows for it (null = the whole repo)
//   sizeGb        the size of that version in GB (10^9 bytes), without helper files
//   helperGb      the size of the vision file (mmproj-*) that is downloaded with it
//   capabilities  see ABILITIES in describe.js; 'embedding' = for searching documents, not for chatting
//   minMemoryGb   the smallest usual amount of memory it runs in comfortably: files × 1.1 + 2 GB stay under 70% of it
//                 (0 = any computer)
//   note          something to know before downloading (optional)

export const RECOMMENDED = [
  { repo: 'ggml-org/Qwen3.5-4B-GGUF', name: 'Qwen3.5 4B', about: 'Small and quick. A good first model for a computer with 8 GB of memory.',
    file: 'Q4_K_M', sizeGb: 3.03, helperGb: 0.37, capabilities: ['thinking', 'tools', 'vision', 'video'], minMemoryGb: 8 },
  { repo: 'ggml-org/gemma-4-12B-it-GGUF', name: 'Gemma 4 12B', about: 'An all-rounder from Google that also understands sound.',
    file: 'Q4_0', sizeGb: 7.22, helperGb: 0.16, capabilities: ['thinking', 'tools', 'vision', 'video', 'audio'], minMemoryGb: 16 },
  { repo: 'ggml-org/gpt-oss-20b-GGUF', name: 'gpt-oss 20B', about: 'OpenAI’s open model for reasoning and tasks with tools. Text only.',
    file: 'MXFP4', sizeGb: 12.11, helperGb: 0, capabilities: ['thinking', 'tools'], minMemoryGb: 24 },
  // ggml-org/Muse-Glimmer-1.5-30B-GGUF has the same model as a larger Q4_K_M file (19.25 GB + 2.06 GB for vision).
  { repo: 'meta-models/Muse-Glimmer-1.5-30B-GGUF', name: 'Muse Glimmer 1.5 30B', about: 'Meta’s new model for coding and long tasks with tools.',
    file: 'Q4_K', sizeGb: 15.69, helperGb: 1.66, capabilities: ['thinking', 'tools', 'vision', 'video'], minMemoryGb: 32,
    note: 'Pictures and video need a llama.cpp engine from 19 December 2026 or later.' },
  { repo: 'ggml-org/Qwen3.8-27B-GGUF', name: 'Qwen3.8 27B', about: 'Strong at coding, documents and research.',
    file: 'Q4_K_M', sizeGb: 19.4, helperGb: 0.63, capabilities: ['thinking', 'tools', 'vision', 'video'], minMemoryGb: 32 },
  { repo: 'ggml-org/Qwen4-35B-A3B-GGUF', name: 'Qwen4 35B', about: 'Fast for its size, and good with very long conversations.',
    file: 'Q4_K_M', sizeGb: 32.9, helperGb: 0.61, capabilities: ['thinking', 'tools', 'vision'], minMemoryGb: 64,
    note: 'Needs a llama.cpp engine from 3 December 2026 or later.' },
  { repo: 'sentence-transformers/all-MiniLM-L6-v2', name: 'MiniLM L6', about: 'Lets knowledge bases find text by meaning. Not a chat model.',
    file: null, sizeGb: 0.09, helperGb: 0, capabilities: ['embedding'], minMemoryGb: 0 },
];
