// Plain words for what a model is and can do. Used by the library, the search window and the recommended list.

const ABILITIES = { thinking: 'think before answering', tools: 'use tools', vision: 'see pictures', video: 'watch video', audio: 'hear audio' };

export const TYPE_LABEL = { mlx: 'MLX', gguf: 'GGUF', stt: 'WHISPER', tts: 'TTS', embedding: 'EMBEDDING', image: 'IMAGE', reranker: 'RERANKER' };
export const TASK_LABEL = { chat: 'Chat', embedding: 'Embedding', reranker: 'Reranker', stt: 'Speech to text', tts: 'Text to speech', image: 'Image generation' };
export const TASK_ICON = { stt: 'mic', tts: 'vital_signs', image: 'image', reranker: 'sort', embedding: 'database' };

/** ['tools', 'vision'] → 'Can use tools and see pictures.' Empty when nothing is known. */
export function abilitySentence(list) {
  const words = Object.keys(ABILITIES).filter((k) => list.includes(k)).map((k) => ABILITIES[k]);
  if (!words.length) return '';
  return `Can ${words.length > 1 ? `${words.slice(0, -1).join(', ')} and ${words.at(-1)}` : words[0]}.`;
}
/** The same from a model's `capabilities` (what ui.js capChips shows as chips). */
export function describeCaps(caps) {
  if (!caps) return '';
  return abilitySentence([caps.reasoning?.supported && 'thinking', caps.tools === true && 'tools', caps.vision === true && 'vision', caps.audio === true && 'audio'].filter(Boolean));
}
