// A bot in a link: its source, compressed, after the #. That part of an address is never sent
// to a server, so a shared bot is only seen by whoever opens the link.
export const MAX_SOURCE = 20_000;

const pump = async (bytes: Uint8Array, through: ReadableWritablePair<Uint8Array, BufferSource>, limit = Infinity) => {
  const reader = new Blob([bytes as BlobPart]).stream().pipeThrough(through).getReader();
  const parts: Uint8Array[] = [];
  let size = 0;
  for (;;) {
    const { done, value } = await reader.read();
    if (done) break;
    size += value.length;
    if (size > limit) {
      await reader.cancel();
      throw new Error("too long");
    }
    parts.push(value);
  }
  const out = new Uint8Array(size);
  let at = 0;
  for (const p of parts) out.set(p, at), (at += p.length);
  return out;
};

export async function encode(source: string): Promise<string> {
  const z = await pump(new TextEncoder().encode(source), new CompressionStream("deflate-raw"));
  let s = "";
  for (const b of z) s += String.fromCharCode(b);
  return btoa(s).replaceAll("+", "-").replaceAll("/", "_").replaceAll("=", "");
}

/** The source in a link, or null if it is damaged or longer than the editor allows. */
export async function decode(text: string): Promise<string | null> {
  try {
    const s = atob(text.replaceAll("-", "+").replaceAll("_", "/"));
    const z = Uint8Array.from(s, (c) => c.charCodeAt(0));
    // stop unpacking past the limit: a small link can hold a very long text
    const raw = await pump(z, new DecompressionStream("deflate-raw"), MAX_SOURCE * 4);
    const source = new TextDecoder("utf-8", { fatal: true }).decode(raw);
    return source.length <= MAX_SOURCE ? source : null;
  } catch {
    return null;
  }
}
