// Browser-native Nintendo NUS downloader & decryptor for Wii U GamePad firmware.
// Downloads ONLY the two official GamePad titles (~15 MB total):
//   - Firmware:      USA 0005001010043100 | EUR 0005001010043200 | JPN 0005001010043000
//   - Language Pack: USA 0005001010044100 | EUR 0005001010044200 | JPN 0005001010044000
// Decrypts 100% locally in the browser via WebCrypto (AES-128-CBC + SHA-1), then invokes
// the C++ WASM builder (gamepad_builder.cpp + tvcode_builder.cpp) to produce flash.bin
// (including our open-source TVcode v3 IR remote database) and uic_eeprom.bin.

export interface ProvisionProgress {
  fraction: number; // 0..1
  stage: string;
  detail: string;
}

export interface DecryptedNusFile {
  path: string;
  data: Uint8Array;
}

export interface ProvisionResult {
  fwBlob: Uint8Array;
  langName: string;
  langBlob: Uint8Array | null;
}

const DRC_FW_TID: Record<number, { tid: string; version: number }> = {
  0: { tid: '0005001010043100', version: 6412 }, // USA
  1: { tid: '0005001010043200', version: 6412 }, // EUR
  2: { tid: '0005001010043000', version: 6412 }, // JPN
};

const DRC_LANG_TID: Record<number, { tid: string; version: number; preferred: string }> = {
  0: { tid: '0005001010044100', version: 5890, preferred: 'lang_00.bin' }, // USA
  1: { tid: '0005001010044200', version: 5890, preferred: 'lang_04.bin' }, // EUR
  2: { tid: '0005001010044000', version: 5890, preferred: 'lang_12.bin' }, // JPN
};

export function parseHex16(input: string): Uint8Array | null {
  const clean = input.replace(/[\s:-]/g, '');
  if (!/^[0-9a-fA-F]{32}$/.test(clean)) return null;
  const out = new Uint8Array(16);
  for (let i = 0; i < 16; i++) {
    out[i] = parseInt(clean.slice(i * 2, i * 2 + 2), 16);
  }
  return out;
}

function readBe16(b: Uint8Array, o: number): number {
  return (b[o] << 8) | b[o + 1];
}

function readBe32(b: Uint8Array, o: number): number {
  return ((b[o] << 24) | (b[o + 1] << 16) | (b[o + 2] << 8) | b[o + 3]) >>> 0;
}

function readBe64(b: Uint8Array, o: number): number {
  const hi = readBe32(b, o);
  const lo = readBe32(b, o + 4);
  return hi * 0x100000000 + lo;
}

function hex8(n: number): string {
  return (n >>> 0).toString(16).padStart(8, '0');
}

function sigSize(sigType: number): number {
  switch (sigType) {
    case 0x00010000:
    case 0x00010003:
      return 0x240; // RSA-4096
    case 0x00010001:
    case 0x00010004:
      return 0x140; // RSA-2048
    case 0x00010002:
    case 0x00010005:
      return 0x80; // ECDSA
    default:
      return 0x140;
  }
}

// WebCrypto AES-128-CBC decrypt without PKCS#7 padding check (raw CBC block decrypt).
// WebCrypto's AES-CBC always expects valid PKCS#7 padding at the end, so we append one
// synthetic block that decrypts cleanly to 0x10*16 padding, then strip it!
async function aes128CbcDecryptRaw(
  keyBytes: Uint8Array,
  iv: Uint8Array,
  ciphertext: Uint8Array,
): Promise<Uint8Array> {
  if (ciphertext.byteLength === 0) return new Uint8Array(0);
  const alignedLen = ciphertext.byteLength & ~15;
  const ct = ciphertext.subarray(0, alignedLen);

  // Import raw key for both encrypt (to forge valid final padding block) and decrypt
  const cryptoKey = await crypto.subtle.importKey(
    'raw',
    new Uint8Array(keyBytes),
    { name: 'AES-CBC' },
    false,
    ['encrypt', 'decrypt'],
  );

  // Encrypt an empty plaintext with IV = last ciphertext block to obtain a valid PKCS#7 0x10*16 block
  const lastBlock = alignedLen >= 16 ? ct.subarray(alignedLen - 16, alignedLen) : iv;
  const padBlockBuf = await crypto.subtle.encrypt(
    { name: 'AES-CBC', iv: new Uint8Array(lastBlock) },
    cryptoKey,
    new Uint8Array(0),
  );
  const padded = new Uint8Array(alignedLen + 16);
  padded.set(ct, 0);
  padded.set(new Uint8Array(padBlockBuf), alignedLen);

  const plainBuf = await crypto.subtle.decrypt(
    { name: 'AES-CBC', iv: new Uint8Array(iv) },
    cryptoKey,
    padded,
  );
  return new Uint8Array(plainBuf, 0, alignedLen);
}

async function sha1(data: Uint8Array): Promise<Uint8Array> {
  const buf = await crypto.subtle.digest('SHA-1', new Uint8Array(data));
  return new Uint8Array(buf);
}

function bytesEqual(a: Uint8Array, b: Uint8Array): boolean {
  if (a.length !== b.length) return false;
  for (let i = 0; i < a.length; i++) if (a[i] !== b[i]) return false;
  return true;
}

interface ContentRecord {
  cid: number;
  index: number;
  type: number;
  size: number;
  sha1: Uint8Array;
}

async function fetchBytes(
  url: string,
  signal?: AbortSignal,
  onBytes?: (loaded: number, total: number) => void,
): Promise<Uint8Array> {
  let resp: Response;
  try {
    resp = await fetch(url, { signal, mode: 'cors', credentials: 'omit' });
  } catch (err) {
    if (signal?.aborted) throw new Error('Cancelled');
    throw new Error(
      `Could not reach firmware server (${url}). Check the relay URL under Firmware server.`,
    );
  }
  if (!resp.ok) {
    throw new Error(`Server returned HTTP ${resp.status} for ${url}`);
  }
  const total = Number(resp.headers.get('content-length') || 0);
  if (!resp.body || !onBytes) {
    const ab = await resp.arrayBuffer();
    onBytes?.(ab.byteLength, total || ab.byteLength);
    return new Uint8Array(ab);
  }
  const reader = resp.body.getReader();
  const chunks: Uint8Array[] = [];
  let loaded = 0;
  for (;;) {
    const { done, value } = await reader.read();
    if (done) break;
    chunks.push(value);
    loaded += value.byteLength;
    onBytes(loaded, total || loaded);
  }
  const out = new Uint8Array(loaded);
  let off = 0;
  for (const c of chunks) {
    out.set(c, off);
    off += c.byteLength;
  }
  return out;
}

function buildUrl(baseUrl: string, tid: string, file: string): string {
  const b = baseUrl.replace(/\/+$/, '');
  return `${b}/${tid}/${file}`;
}

async function downloadAndDecryptTitle(
  baseUrl: string,
  tid: string,
  preferredVersion: number,
  commonKey: Uint8Array,
  signal: AbortSignal | undefined,
  onStep: (fraction: number, detail: string) => void,
): Promise<DecryptedNusFile[]> {
  onStep(0.02, `Downloading ${tid} metadata…`);
  let tmd: Uint8Array;
  try {
    tmd = await fetchBytes(buildUrl(baseUrl, tid, `tmd.${preferredVersion}`), signal);
  } catch {
    tmd = await fetchBytes(buildUrl(baseUrl, tid, 'tmd'), signal);
  }
  const cetk = await fetchBytes(buildUrl(baseUrl, tid, 'cetk'), signal);

  // Parse ticket (CETK) to decrypt title key with Wii U Common Key
  if (cetk.byteLength < 0x200) throw new Error(`Invalid ticket for ${tid}`);
  const tikHdrOff = sigSize(readBe32(cetk, 0));
  const encTitleKey = cetk.subarray(tikHdrOff + 0x7f, tikHdrOff + 0x8f);
  const tikTitleId = cetk.subarray(tikHdrOff + 0x9c, tikHdrOff + 0xa4);
  const titleKeyIv = new Uint8Array(16);
  titleKeyIv.set(tikTitleId, 0);
  const titleKey = await aes128CbcDecryptRaw(commonKey, titleKeyIv, encTitleKey);

  // Parse v1 TMD content records
  const tmdHdrOff = sigSize(readBe32(tmd, 0));
  const contentCount = readBe16(tmd, tmdHdrOff + 0x9e);
  const contentRecOff = tmdHdrOff + 0x9c4; // v1 TMD: 0xA4 header + 64*36 content info records
  const contents: ContentRecord[] = [];
  for (let i = 0; i < contentCount; i++) {
    const o = contentRecOff + i * 48;
    if (o + 48 > tmd.byteLength) break;
    contents.push({
      cid: readBe32(tmd, o),
      index: readBe16(tmd, o + 4),
      type: readBe16(tmd, o + 6),
      size: readBe64(tmd, o + 8),
      sha1: tmd.subarray(o + 16, o + 36),
    });
  }
  if (contents.length === 0) throw new Error(`No contents in TMD for ${tid}`);

  // Download & decrypt content 0 (FST)
  const fstRec = contents[0];
  onStep(0.08, `Downloading file table (${hex8(fstRec.cid)})…`);
  const fstEnc = await fetchBytes(buildUrl(baseUrl, tid, hex8(fstRec.cid)), signal);
  const fstIv = new Uint8Array(16);
  fstIv[0] = (fstRec.index >> 8) & 0xff;
  fstIv[1] = fstRec.index & 0xff;
  const fst = await aes128CbcDecryptRaw(titleKey, fstIv, fstEnc);

  // Validate FST magic ("FST\0") — catches wrong Wii U Common Key immediately!
  if (fst.byteLength < 0x20 || fst[0] !== 0x46 || fst[1] !== 0x53 || fst[2] !== 0x54 || fst[3] !== 0x00) {
    throw new Error('Could not decrypt firmware — check your Wii U Common Key.');
  }

  // Parse FST clusters & file entries
  const exHdrSize = readBe32(fst, 0x04);
  const clusterCount = readBe32(fst, 0x08);
  const entriesOff = 0x20 + clusterCount * 0x20;
  if (entriesOff + 16 > fst.byteLength) throw new Error('Corrupt FST in NUS title');
  const totalEntries = readBe32(fst, entriesOff + 0x08);
  const stringTableOff = entriesOff + totalEntries * 16;

  interface FstFile {
    path: string;
    offset: number;
    size: number;
    contentIdx: number;
  }

  const readCString = (off: number): string => {
    let end = off;
    while (end < fst.byteLength && fst[end] !== 0) end++;
    return new TextDecoder().decode(fst.subarray(off, end));
  };

  const files: FstFile[] = [];
  const dirStack: { name: string; endIdx: number }[] = [];

  for (let i = 1; i < totalEntries; i++) {
    while (dirStack.length > 0 && i >= dirStack[dirStack.length - 1].endIdx) {
      dirStack.pop();
    }
    const eo = entriesOff + i * 16;
    const typeAndName = readBe32(fst, eo);
    const flags = (typeAndName >>> 24) & 0xff;
    const nameOff = typeAndName & 0x00ffffff;
    const name = readCString(stringTableOff + nameOff);
    const isDir = (flags & 0x01) !== 0;
    const isDeleted = (flags & 0x80) !== 0;
    const val1 = readBe32(fst, eo + 4);
    const val2 = readBe32(fst, eo + 8);
    const contentIdx = readBe16(fst, eo + 14);

    if (isDir) {
      dirStack.push({ name, endIdx: val2 });
    } else if (!isDeleted) {
      const fullPath = [...dirStack.map((d) => d.name), name].join('/');
      files.push({
        path: fullPath,
        offset: val1 * exHdrSize,
        size: val2,
        contentIdx,
      });
    }
  }

  // Group files by contentIdx so we only download needed contents
  const neededContents = new Set<number>(files.map((f) => f.contentIdx));
  const decryptedByContent = new Map<number, Uint8Array>();

  const neededRecs = contents.filter((c) => neededContents.has(c.index));
  const totalBytes = neededRecs.reduce((acc, r) => acc + r.size, 0) || 1;
  let downloadedBytes = 0;

  for (const rec of neededRecs) {
    const cidHex = hex8(rec.cid);
    const enc = await fetchBytes(buildUrl(baseUrl, tid, cidHex), signal, (loaded) => {
      const frac = 0.12 + 0.84 * Math.min(1, (downloadedBytes + loaded) / totalBytes);
      onStep(frac, `Downloading ${cidHex} (${(loaded / (1024 * 1024)).toFixed(1)} MB)…`);
    });
    downloadedBytes += rec.size;

    const isHashed = (rec.type & 0x0002) !== 0;
    if (isHashed) {
      // Hash-clustered 0x10000-byte blocks (0x400 H0/H1/H2 hash block + 0xFC00 payload per chunk)
      const chunkCount = Math.floor(enc.byteLength / 0x10000);
      const out = new Uint8Array(chunkCount * 0xfc00);
      for (let c = 0; c < chunkCount; c++) {
        const chunk = enc.subarray(c * 0x10000, (c + 1) * 0x10000);
        const h0Iv = new Uint8Array(16);
        const h0Block = await aes128CbcDecryptRaw(titleKey, h0Iv, chunk.subarray(0, 0x400));
        const h0Idx = c & 0x0f;
        const dataIv = h0Block.subarray(h0Idx * 20, h0Idx * 20 + 16);
        const plain = await aes128CbcDecryptRaw(titleKey, dataIv, chunk.subarray(0x400, 0x10000));
        out.set(plain, c * 0xfc00);
      }
      decryptedByContent.set(rec.index, out);
    } else {
      const iv = new Uint8Array(16);
      iv[0] = (rec.index >> 8) & 0xff;
      iv[1] = rec.index & 0xff;
      const plain = await aes128CbcDecryptRaw(titleKey, iv, enc);
      const digest = await sha1(plain.subarray(0, rec.size));
      if (!bytesEqual(digest, rec.sha1)) {
        throw new Error(`Checksum mismatch on content ${cidHex}`);
      }
      decryptedByContent.set(rec.index, plain);
    }
  }

  const results: DecryptedNusFile[] = [];
  for (const f of files) {
    const contentBuf = decryptedByContent.get(f.contentIdx);
    if (!contentBuf) continue;
    if (f.offset + f.size <= contentBuf.byteLength) {
      results.push({
        path: f.path,
        data: contentBuf.slice(f.offset, f.offset + f.size),
      });
    }
  }
  onStep(1.0, `Verified ${results.length} files.`);
  return results;
}

function findIndxFile(files: DecryptedNusFile[]): DecryptedNusFile | null {
  for (const f of files) {
    if (f.data.byteLength < 0x10000) continue;
    for (const off of [0x5010, 0x10, 0x0]) {
      if (
        f.data.byteLength >= off + 0x40 &&
        f.data[off + 8] === 0x49 && // I
        f.data[off + 9] === 0x4e && // N
        f.data[off + 10] === 0x44 && // D
        f.data[off + 11] === 0x58 // X
      ) {
        return f;
      }
    }
  }
  return null;
}

export async function downloadGamepadNusFiles(
  region: 0 | 1 | 2,
  commonKeyHex: string,
  nusBaseUrl: string,
  onProgress: (p: ProvisionProgress) => void,
  signal?: AbortSignal,
): Promise<ProvisionResult> {
  const commonKey = parseHex16(commonKeyHex);
  if (!commonKey) {
    throw new Error('Wii U Common Key needs 32 hexadecimal digits.');
  }
  if (!nusBaseUrl.trim()) {
    throw new Error(
      'Enter a relay URL under Firmware server or import your files.',
    );
  }

  const fwInfo = DRC_FW_TID[region] ?? DRC_FW_TID[0];
  const langInfo = DRC_LANG_TID[region] ?? DRC_LANG_TID[0];

  onProgress({ fraction: 0.02, stage: 'Downloading GamePad firmware…', detail: fwInfo.tid });
  const fwFiles = await downloadAndDecryptTitle(
    nusBaseUrl,
    fwInfo.tid,
    fwInfo.version,
    commonKey,
    signal,
    (f, detail) =>
      onProgress({
        fraction: 0.02 + f * 0.56,
        stage: 'Downloading GamePad firmware…',
        detail,
      }),
  );

  const fwEntry = findIndxFile(fwFiles);
  if (!fwEntry) {
    throw new Error('Could not locate DRC firmware volume inside downloaded title.');
  }

  onProgress({ fraction: 0.6, stage: 'Downloading language pack…', detail: langInfo.tid });
  const langFiles = await downloadAndDecryptTitle(
    nusBaseUrl,
    langInfo.tid,
    langInfo.version,
    commonKey,
    signal,
    (f, detail) =>
      onProgress({
        fraction: 0.6 + f * 0.3,
        stage: 'Downloading language pack…',
        detail,
      }),
  );

  const langEntry =
    langFiles.find((f) => f.path.includes(langInfo.preferred) && f.data.byteLength > 0x5010) ??
    langFiles.find((f) => f.path.includes('lang_') && f.data.byteLength > 0x5010) ??
    null;

  onProgress({
    fraction: 0.92,
    stage: 'Building flash image and TV remote codes…',
    detail: '32 MB flash + open-source TVcode v3 IR database',
  });

  return {
    fwBlob: fwEntry.data,
    langName: langEntry ? langEntry.path.split('/').pop() || langInfo.preferred : langInfo.preferred,
    langBlob: langEntry ? langEntry.data : null,
  };
}
