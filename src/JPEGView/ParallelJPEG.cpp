// Parallel baseline JPEG decoder using libjpeg-turbo internals.
// Splits MCU rows into independent bands decoded concurrently on worker threads.
// Uses a speculative parallel entropy walk to determine start bit states without serial prescan.

#include "stdafx.h"
#define JPEG_INTERNALS
#include "ParallelJPEG.h"
#include "ProcessorCount.h"
#include "jconfig.h"
#include "jpeglib.h"
#include "jdhuff.h"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <setjmp.h>
#include <thread>
#include <vector>
#include <intrin.h>
#ifdef JPEGVIEW_DECODE_PROFILE
#include <chrono>
#include <cstdio>
#endif

namespace ParallelJPEG {

// Error handling via longjmp to safely handle corrupt stream data
struct ErrMgr {
	jpeg_error_mgr pub;
	jmp_buf jmp;
};

static void error_exit(j_common_ptr cinfo) {
	ErrMgr* e = reinterpret_cast<ErrMgr*>(cinfo->err);
	longjmp(e->jmp, 1);
}

static void output_message(j_common_ptr, int) {
	// Suppress stderr noise for warnings
}

// Replicated private decoder layout matching jdhuff.c
struct savable_state_ {
	int last_dc_val[MAX_COMPS_IN_SCAN];
};

struct huff_entropy_decoder_ {
	struct jpeg_entropy_decoder pub;
	bitread_perm_state bitstate;
	savable_state_ saved;
	unsigned int restarts_to_go;
	d_derived_tbl* dc_derived_tbls[NUM_HUFF_TBLS];
	d_derived_tbl* ac_derived_tbls[NUM_HUFF_TBLS];
	d_derived_tbl* dc_cur_tbls[D_MAX_BLOCKS_IN_MCU];
	d_derived_tbl* ac_cur_tbls[D_MAX_BLOCKS_IN_MCU];
	boolean dc_needed[D_MAX_BLOCKS_IN_MCU];
	boolean ac_needed[D_MAX_BLOCKS_IN_MCU];
};

struct RowState {
	const JOCTET* next_input_byte = nullptr;
	bit_buf_type get_buffer = 0;
	int bits_left = 0;
	int last_dc[MAX_COMPS_IN_SCAN] = { 0 };
	int unread_marker = 0;
};

struct ScanInfo {
	int width = 0, height = 0, comps = 0;
	int mcuWidth = 0, mcuHeight = 0;
	int mcusPerRow = 0, mcuRows = 0;
	long sosEnd = 0;         // offset after SOS header (start of entropy data)
	long eoiPos = 0;         // offset of EOI marker
	const unsigned char* fileBase = nullptr;
	int subsampling = -1;    // matches TJSAMP enum (0=444, 1=422, 2=420, 4=440, 5=411)
	std::vector<RowState> rowStates; // [r] = state before MCU row r
};

static inline long parseSegLen(const unsigned char* p) {
	return (static_cast<long>(p[0]) << 8) | p[1];
}

// Walk JPEG markers to find SOS end, EOI offset, and frame geometry.
static bool findSegments(const unsigned char* buf, long sz, long* sosEnd, long* eoiPos,
	int* width, int* height, int* comps, int* mcuW, int* mcuH, int* precision, bool* progressive, long* restartInterval) {
	long i = 2;
	bool inScan = false;
	int maxH = 1, maxV = 1;
	*width = *height = *comps = 0;
	*mcuW = *mcuH = 0;
	*precision = 0;
	*progressive = false;
	*restartInterval = 0;

	while (i < sz - 1) {
		if (inScan) {
			const unsigned char* p = static_cast<const unsigned char*>(memchr(buf + i, 0xFF, static_cast<size_t>(sz - i)));
			if (p == nullptr) return false;
			i = static_cast<long>(p - buf);
			if (i >= sz - 1) return false;
			int m = buf[i + 1];
			if (m == 0xD9) { *eoiPos = i; return true; }
			if (m >= 0xD0 && m <= 0xD7) { i += 2; continue; }
			if (m == 0x00) { i += 2; continue; }
			if (m == 0xFF) { i++; continue; }
			if (m == 0xDA) {
				if (!*progressive) return false; // Multi-scan unsupported for baseline
				i += 2;
				continue;
			}
			i += 2;
			continue;
		}

		if (buf[i] != 0xFF) { i++; continue; }
		int m = buf[i + 1];
		// Skip extra 0xFF padding bytes between markers
		while (m == 0xFF) {
			i++;
			if (i >= sz - 1) return false;
			m = buf[i + 1];
		}

		// Standalone markers without payload
		if (m == 0xD8 || m == 0xD9 || (m >= 0xD0 && m <= 0xD7) || m == 0x01) {
			i += 2;
			continue;
		}

		if (i + 3 >= sz) return false;
		int len = static_cast<int>(parseSegLen(buf + i + 2));
		if (len < 2 || i + 2 + len > sz) return false;

		if (m == 0xDA) { // SOS
			if (*sosEnd == 0) {
				*sosEnd = i + 2 + len;
			}
			inScan = true;
			i = i + 2 + len;
			continue;
		}

		if (m == 0xDD) { // DRI
			if (len >= 4) {
				*restartInterval = (static_cast<long>(buf[i + 4]) << 8) | buf[i + 5];
			}
			i += 2 + len;
			continue;
		}

		if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) { // SOF
			*progressive = (m == 0xC2);
			if (m != 0xC0 && m != 0xC2) return false; // Baseline SOF0 and Progressive SOF2 supported
			if (len < 8) return false;
			*precision = buf[i + 4];
			*height = (static_cast<int>(buf[i + 5]) << 8) | buf[i + 6];
			*width = (static_cast<int>(buf[i + 7]) << 8) | buf[i + 8];
			*comps = buf[i + 9];
			if (len < 8 + *comps * 3) return false;
			for (int c = 0; c < *comps; c++) {
				int h = buf[i + 11 + c * 3] >> 4;
				int v = buf[i + 11 + c * 3] & 0x0F;
				if (h > maxH) maxH = h;
				if (v > maxV) maxV = v;
			}
			*mcuW = 8 * maxH;
			*mcuH = 8 * maxV;
			i += 2 + len;
			continue;
		}

		i += 2 + len;
	}
	return false;
}

// Setup libjpeg decompression context and validate baseline header parameters
struct PrescanCtx {
	jpeg_decompress_struct cinfo;
	ErrMgr err;
	bool initialized = false;
};

static bool prescanSetup(const unsigned char* buf, long sz, ScanInfo& si, PrescanCtx& ctx) {
	ctx.initialized = false;
	long sosEnd = 0, eoiPos = 0;
	bool progressive = false;
	long restartInt = 0;
	int precision = 0, w = 0, h = 0, comps = 0, mcuW = 0, mcuH = 0;

	if (!findSegments(buf, sz, &sosEnd, &eoiPos, &w, &h, &comps, &mcuW, &mcuH, &precision, &progressive, &restartInt)) {
		return false;
	}
	if (progressive || precision != 8 || restartInt != 0 || comps != 3) {
		return false;
	}

	ctx.cinfo.err = jpeg_std_error(&ctx.err.pub);
	ctx.err.pub.error_exit = error_exit;
	ctx.err.pub.emit_message = output_message;
	if (setjmp(ctx.err.jmp)) {
		jpeg_destroy_decompress(&ctx.cinfo);
		return false;
	}

	jpeg_create_decompress(&ctx.cinfo);
	ctx.initialized = true;
	jpeg_mem_src(&ctx.cinfo, buf, sz);
	if (jpeg_read_header(&ctx.cinfo, TRUE) != JPEG_HEADER_OK) {
		jpeg_destroy_decompress(&ctx.cinfo);
		ctx.initialized = false;
		return false;
	}
	if (ctx.cinfo.progressive_mode || ctx.cinfo.data_precision != 8 || ctx.cinfo.arith_code || ctx.cinfo.restart_interval != 0) {
		jpeg_destroy_decompress(&ctx.cinfo);
		ctx.initialized = false;
		return false;
	}
	jpeg_start_decompress(&ctx.cinfo);

	si.width = w;
	si.height = h;
	si.comps = comps;
	si.mcuWidth = mcuW;
	si.mcuHeight = mcuH;
	si.mcusPerRow = ctx.cinfo.MCUs_per_row;
	si.mcuRows = ctx.cinfo.MCU_rows_in_scan;
	si.sosEnd = sosEnd;
	si.eoiPos = eoiPos;
	si.fileBase = buf;
	if (si.mcuRows < 2 || si.mcusPerRow < 1) {
		jpeg_destroy_decompress(&ctx.cinfo);
		ctx.initialized = false;
		return false;
	}

	int hmax = 0, vmax = 0;
	for (int c = 0; c < ctx.cinfo.num_components; c++) {
		if (ctx.cinfo.comp_info[c].h_samp_factor > hmax) hmax = ctx.cinfo.comp_info[c].h_samp_factor;
		if (ctx.cinfo.comp_info[c].v_samp_factor > vmax) vmax = ctx.cinfo.comp_info[c].v_samp_factor;
	}
	int h1 = ctx.cinfo.comp_info[1].h_samp_factor;
	int v1 = ctx.cinfo.comp_info[1].v_samp_factor;
	si.subsampling = -1;
	if (h1 == hmax && v1 == vmax) si.subsampling = 0;             // 444
	else if (h1 == hmax && v1 * 2 == vmax) si.subsampling = 4;    // 440
	else if (h1 * 2 == hmax && v1 == vmax) si.subsampling = 1;    // 422
	else if (h1 * 2 == hmax && v1 * 2 == vmax) si.subsampling = 2; // 420
	else if (h1 * 4 == hmax && v1 == vmax) si.subsampling = 5;    // 411

	si.rowStates.resize(si.mcuRows + 1);
	huff_entropy_decoder_* hd = reinterpret_cast<huff_entropy_decoder_*>(ctx.cinfo.entropy);
	RowState rs;
	rs.next_input_byte = ctx.cinfo.src->next_input_byte;
	rs.get_buffer = hd->bitstate.get_buffer;
	rs.bits_left = hd->bitstate.bits_left;
	memcpy(rs.last_dc, hd->saved.last_dc_val, sizeof(rs.last_dc));
	rs.unread_marker = ctx.cinfo.unread_marker;
	si.rowStates[0] = rs;
	return true;
}

// Fallback sequential prescan
static bool prescanRun(PrescanCtx& ctx, ScanInfo& si) {
	if (setjmp(ctx.err.jmp)) {
		jpeg_destroy_decompress(&ctx.cinfo);
		return false;
	}
	huff_entropy_decoder_* hd = reinterpret_cast<huff_entropy_decoder_*>(ctx.cinfo.entropy);
	bool ok = true;
	for (int r = 0; r < si.mcuRows && ok; r++) {
		for (int m = 0; m < si.mcusPerRow; m++) {
			if (!ctx.cinfo.entropy->decode_mcu(&ctx.cinfo, nullptr)) {
				ok = false;
				break;
			}
		}
		RowState rs2;
		rs2.next_input_byte = ctx.cinfo.src->next_input_byte;
		rs2.get_buffer = hd->bitstate.get_buffer;
		rs2.bits_left = hd->bitstate.bits_left;
		memcpy(rs2.last_dc, hd->saved.last_dc_val, sizeof(rs2.last_dc));
		rs2.unread_marker = ctx.cinfo.unread_marker;
		si.rowStates[r + 1] = rs2;
	}
	jpeg_destroy_decompress(&ctx.cinfo);
	return ok;
}

// Decode a band directly from borrowed input into the destination image.
static bool decodeBand(const unsigned char* buf, long size, const ScanInfo& si, int rowA, int rowB,
	unsigned char* target, int pitch, int bandStartRowPx) {
	jpeg_decompress_struct cinfo;
	ErrMgr err;
	cinfo.err = jpeg_std_error(&err.pub);
	err.pub.error_exit = error_exit;
	err.pub.emit_message = output_message;
	if (setjmp(err.jmp)) {
		jpeg_destroy_decompress(&cinfo);
		return false;
	}

	jpeg_create_decompress(&cinfo);
	jpeg_mem_src(&cinfo, buf, size);
	if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
		jpeg_destroy_decompress(&cinfo);
		return false;
	}
	cinfo.out_color_space = JCS_EXT_BGR;
	cinfo.dct_method = JDCT_IFAST;
	cinfo.do_fancy_upsampling = FALSE;
	cinfo.dither_mode = JDITHER_NONE;
	jpeg_start_decompress(&cinfo);

	const RowState& rs = si.rowStates[rowA];
	huff_entropy_decoder_* hd = reinterpret_cast<huff_entropy_decoder_*>(cinfo.entropy);
	hd->bitstate.get_buffer = rs.get_buffer;
	hd->bitstate.bits_left = rs.bits_left;
	memcpy(hd->saved.last_dc_val, rs.last_dc, sizeof(rs.last_dc));
	cinfo.entropy->insufficient_data = FALSE;

	// Borrow original compressed bytes. Stop at the requested band's row
	// count rather than synthesizing/copying another JPEG just to change SOF.
	cinfo.src->next_input_byte = rs.next_input_byte;
	cinfo.src->bytes_in_buffer = size - (rs.next_input_byte - si.fileBase);
	cinfo.unread_marker = 0;

	const int bandHeight = min(si.height-bandStartRowPx, (rowB-rowA)*si.mcuHeight);
	JSAMPROW rows[16];
	while ((int)cinfo.output_scanline < bandHeight) {
		int start = static_cast<int>(cinfo.output_scanline);
		int n = min(16, bandHeight-start);
		for (int r = 0; r < n; r++) {
			rows[r] = target + static_cast<size_t>(bandStartRowPx + start + r) * pitch;
		}
		JDIMENSION ret = jpeg_read_scanlines(&cinfo, rows, n);
		if (ret == 0) {
			jpeg_destroy_decompress(&cinfo);
			return false;
		}
	}
	jpeg_destroy_decompress(&cinfo);
	return true;
}

// Speculative parallel entropy walker structures
struct FastTbl {
	JLONG maxcode[18];
	JLONG valoffset[18];
	int lookup[1 << 8];
	unsigned char huffval[256];
	// AC entropy prescan does not need coefficient values. Resolve the code,
	// amplitude bit count and zero run in one lookup for <=12-bit codes.
	uint16_t acSkip[4096];
	uint32_t dcValue[4096];
};

static void CopyDerivedTbl(FastTbl& dst, const d_derived_tbl* src, bool ac = false) {
	if (src == nullptr) {
		memset(&dst, 0, sizeof(dst));
		return;
	}
	memcpy(dst.maxcode, src->maxcode, sizeof(dst.maxcode));
	memcpy(dst.valoffset, src->valoffset, sizeof(dst.valoffset));
	memcpy(dst.lookup, src->lookup, sizeof(dst.lookup));
	if (src->pub != nullptr) {
		memcpy(dst.huffval, src->pub->huffval, sizeof(dst.huffval));
	} else {
		memset(dst.huffval, 0, sizeof(dst.huffval));
	}
	if (ac) {
		for (unsigned int prefix = 0; prefix < 4096; ++prefix) {
			uint16_t entry = 0;
			for (int bits = 1; bits <= 12; ++bits) {
				int code = prefix >> (12 - bits);
				if (code > dst.maxcode[bits]) continue;
				unsigned int symbol = dst.huffval[(code + dst.valoffset[bits]) & 255];
				entry = (uint16_t)(((bits + (symbol & 15)) << 8) | symbol);
				break;
			}
			dst.acSkip[prefix] = entry;
		}
	} else {
		for (unsigned int prefix = 0; prefix < 4096; ++prefix) {
			uint32_t entry = 0;
			for (int bits = 1; bits <= 12; ++bits) {
				int code = prefix >> (12-bits);
				if (code > dst.maxcode[bits]) continue;
				int category = dst.huffval[(code+dst.valoffset[bits]) & 255];
				if (category <= 11 && bits+category <= 12) {
					int delta = 0;
					if (category) {
						delta = (prefix >> (12-bits-category)) & ((1<<category)-1);
						if (delta < (1<<(category-1))) delta += 1-(1<<category);
					}
					entry = ((uint32_t)delta << 8) | (bits+category);
				}
				break;
			}
			dst.dcValue[prefix] = entry;
		}
	}
}

struct WalkState {
	const JOCTET* ptr = nullptr;
	const JOCTET* limit = nullptr;
	uint64_t get_buffer = 0;
	int bits_left = 0;
	int marker = 0;
};

struct WalkerConf {
	const JOCTET* base = nullptr;
	long sosEnd = 0, eoiPos = 0;
	int mcusPerRow = 0;
	int blocksInMCU = 0;
	unsigned char blockComp[D_MAX_BLOCKS_IN_MCU] = { 0 };
	FastTbl dcTbl[NUM_HUFF_TBLS];
	FastTbl acTbl[NUM_HUFF_TBLS];
	unsigned char dcIndex[D_MAX_BLOCKS_IN_MCU] = {};
	unsigned char acIndex[D_MAX_BLOCKS_IN_MCU] = {};
	bool dcNeeded[D_MAX_BLOCKS_IN_MCU] = { false };
	bool acNeeded[D_MAX_BLOCKS_IN_MCU] = { false };
};

struct LogEntry {
	int64_t pos = 0;                           // 8*(ptr-base) - bits_left
	int pred[MAX_COMPS_IN_SCAN] = { 0 };       // Running last_dc_val
};

#define WALK_GET_BYTE(st) { \
	if ((st).ptr + 1 >= (st).limit) { \
		(st).marker = 0xD9; \
		(st).get_buffer <<= 8; \
		(st).bits_left += 8; \
	} else { \
	int c0_ = *(st).ptr++; \
	int c1_ = *(st).ptr; \
	(st).get_buffer = ((st).get_buffer << 8) | c0_; \
	(st).bits_left += 8; \
	if (c0_ == 0xFF) { \
		(st).ptr++; \
		if (c1_ != 0) { \
			(st).marker = c1_; \
			(st).ptr -= 2; \
			(st).get_buffer &= ~static_cast<uint64_t>(0xFF); \
		} \
	} \
	} \
}

static inline void WalkFill(WalkState& st) {
	if (st.bits_left > 16) return;
	uint64_t bytes = 0;
	const bool canLoad = st.ptr <= st.limit - sizeof(bytes);
	if (canLoad) memcpy(&bytes, st.ptr, sizeof(bytes));
	// Detect FF among the six consumed bytes. Most JPEG entropy runs have
	// none, allowing one load/byteswap instead of six byte loads/branches.
	const uint64_t ff = ((~bytes - 0x0101010101010101ull) & bytes & 0x8080808080808080ull);
	if (canLoad && !(ff & 0x0000ffffffffffffull)) {
		st.get_buffer = (st.get_buffer << 48) | (_byteswap_uint64(bytes) >> 16);
		st.ptr += 6;
		st.bits_left += 48;
	} else {
		WALK_GET_BYTE(st) WALK_GET_BYTE(st) WALK_GET_BYTE(st)
		WALK_GET_BYTE(st) WALK_GET_BYTE(st) WALK_GET_BYTE(st)
	}
}
#define WALK_FILL(st) WalkFill(st)

static inline int WalkHuffSymbol(WalkState& st, const FastTbl& tbl) {
	WALK_FILL(st);
	int s = static_cast<int>((st.get_buffer >> (st.bits_left - 8)) & 0xFF);
	s = tbl.lookup[s];
	int nb = s >> 8;
	st.bits_left -= nb;
	s &= 0xFF;
	if (nb > 8) {
		s = static_cast<int>((st.get_buffer >> st.bits_left) & ((static_cast<uint64_t>(1) << nb) - 1));
		while (s > tbl.maxcode[nb]) {
			s <<= 1;
			st.bits_left--;
			s |= static_cast<int>((st.get_buffer >> st.bits_left) & 1);
			nb++;
		}
		s = (nb > 16) ? 0 : tbl.huffval[static_cast<int>(s + tbl.valoffset[nb]) & 0xFF];
	}
	return s;
}

static inline int HuffExtend(int r, int s) {
	return (r < (1 << (s - 1))) ? (r + ((-1) << s) + 1) : r;
}

static bool WalkMCU(const WalkerConf& cfg, WalkState& st, int lastDc[MAX_COMPS_IN_SCAN]) {
	for (int blkn = 0; blkn < cfg.blocksInMCU; blkn++) {
		const FastTbl& dctbl = cfg.dcTbl[cfg.dcIndex[blkn]];
		WALK_FILL(st);
		if (st.marker) return false;
		uint32_t dc = dctbl.dcValue[(st.get_buffer >> (st.bits_left-12)) & 4095];
		int s;
		if (dc) {
			st.bits_left -= dc & 255;
			s = (int32_t)dc >> 8;
		} else {
			s = WalkHuffSymbol(st, dctbl);
			if (st.marker) return false;
			if (s) {
				WALK_FILL(st);
				int r = static_cast<int>((st.get_buffer >> (st.bits_left -= s)) & ((static_cast<uint64_t>(1) << s) - 1));
				s = HuffExtend(r, s);
			}
		}
		if (cfg.dcNeeded[blkn]) {
			int ci = cfg.blockComp[blkn];
			s += lastDc[ci];
			lastDc[ci] = s;
		}
		const FastTbl& actbl = cfg.acTbl[cfg.acIndex[blkn]];
		for (int k = 1; k < 64; k++) {
			WALK_FILL(st);
			if (st.marker) return false;
			uint16_t skip = actbl.acSkip[(st.get_buffer >> (st.bits_left - 12)) & 4095];
			if (skip) {
				while (st.bits_left < (skip >> 8)) { WALK_GET_BYTE(st) }
				if (st.marker) return false;
				st.bits_left -= skip >> 8;
				int symbol = skip & 255;
				if (!(symbol & 15) && symbol != 0xf0) break; // end of block
				k += symbol >> 4;
				continue;
			}
			int sa = WalkHuffSymbol(st, actbl);
			if (st.marker) return false;
			int r = sa >> 4;
			sa &= 15;
			if (sa) {
				k += r;
				WALK_FILL(st);
				st.bits_left -= sa;
			} else {
				if (r != 15) break;
				k += 15;
			}
		}
	}
	return true;
}

static inline int64_t WalkPos(const WalkerConf& cfg, const WalkState& st) {
	return static_cast<int64_t>(8) * (st.ptr - cfg.base) - st.bits_left;
}

static constexpr long WALK_TAIL_MARGIN = 4096;
static constexpr int SNAP_INTERVAL = 16;
static constexpr int HEAD_N = 64;
static constexpr int EXT_N = 64;
static constexpr int MAX_SLICES_CHAIN = 64;

static int WalkProbe(const WalkerConf& cfg, WalkState& st, int lastDc[MAX_COMPS_IN_SCAN],
	int nMCU, LogEntry* log, bool logOn) {
	int done = 0;
	for (int m = 0; m < nMCU; m++) {
		if (!WalkMCU(cfg, st, lastDc)) break;
		if (st.ptr > cfg.base + cfg.eoiPos - WALK_TAIL_MARGIN) break;
		if (logOn) {
			log[done].pos = WalkPos(cfg, st);
			memcpy(log[done].pred, lastDc, sizeof(log[done].pred));
		}
		done++;
	}
	return done;
}

static int64_t WalkScoreAlignment(const WalkerConf& cfg, WalkState st) {
	int lastDc[MAX_COMPS_IN_SCAN] = { 0 };
	int64_t pen = 0;
	int probeRows = 2;
	int n = probeRows * cfg.mcusPerRow;
	LogEntry scratch[16];
	for (int m = 0; m < n; m += 16) {
		int chunk = min(16, n - m);
		int done = WalkProbe(cfg, st, lastDc, chunk, scratch, false);
		if (done < chunk) return _I64_MAX / 2;
		for (int c = 0; c < MAX_COMPS_IN_SCAN; c++) {
			int d = (lastDc[c] < 0) ? -lastDc[c] : lastDc[c];
			if (d > 2047) pen += (d - 2047);
		}
	}
	return pen;
}

static bool BuildCandidate(const WalkerConf& cfg, long B, int o, WalkState& out) {
	if (B > cfg.eoiPos - WALK_TAIL_MARGIN) return false;
	unsigned char u[20];
	long offAfter[20];
	int nu = 0;
	long p = B;
	while (nu < 20 && p < cfg.eoiPos) {
		unsigned char c = cfg.base[p];
		if (c == 0xFF) {
			unsigned char c1 = cfg.base[p + 1];
			if (c1 == 0x00) {
				u[nu] = 0xFF;
				p += 2;
				offAfter[nu++] = p;
				continue;
			}
			break;
		}
		u[nu] = c;
		p++;
		offAfter[nu++] = p;
	}
	if (nu < 8) return false;
	int m = 7;
	while (m < nu && 8 * m - o < 48) m++;

	uint64_t gb = 0;
	for (int i = 0; i < m; i++) gb = (gb << 8) | u[i];
	gb <<= o;
	out.ptr = cfg.base + offAfter[m - 1];
	out.limit = cfg.base + cfg.eoiPos + 2;
	out.get_buffer = gb;
	out.bits_left = 8 * m - o;
	out.marker = 0;
	return true;
}

struct Snap {
	int64_t pos = 0;
	WalkState st;
	int pred[MAX_COMPS_IN_SCAN] = { 0 };
};

struct SliceResult {
	bool walked = false;
	int alignUsed = -1;
	int rankAlign[3] = { -1, -1, -1 };
	std::vector<LogEntry> head, tail;
	std::vector<Snap> snaps;
	long mcus = 0;
	int predEnd[MAX_COMPS_IN_SCAN] = { 0 };
};

static bool WalkSlice(const WalkerConf& cfg, long B, long Bend, int o, SliceResult& w) {
	WalkState st;
	if (B == cfg.sosEnd && o == 0) {
		st.ptr = cfg.base + cfg.sosEnd;
		st.limit = cfg.base + cfg.eoiPos + 2;
		st.get_buffer = 0;
		st.bits_left = 0;
		st.marker = 0;
	} else {
		if (!BuildCandidate(cfg, B, o, st)) return false;
	}

	int lastDc[MAX_COMPS_IN_SCAN] = { 0 };
	const long limit = 8 * Bend;
	w.snaps.clear();
	w.head.clear();
	w.tail.clear();
	w.mcus = 0;
	long est = (Bend - B) / (16 * SNAP_INTERVAL) + 128;
	w.snaps.reserve(est);

	while (WalkPos(cfg, st) < limit) {
		if (st.marker) return false;
		if (st.ptr > cfg.base + cfg.eoiPos - WALK_TAIL_MARGIN) break;
		Snap s;
		s.pos = WalkPos(cfg, st);
		s.st = st;
		memcpy(s.pred, lastDc, sizeof(s.pred));
		if (w.mcus % SNAP_INTERVAL == 0) w.snaps.push_back(s);
		if (static_cast<int>(w.head.size()) < HEAD_N) {
			LogEntry e;
			e.pos = s.pos;
			memcpy(e.pred, lastDc, sizeof(e.pred));
			w.head.push_back(e);
		}
		if (!WalkMCU(cfg, st, lastDc)) return false;
		w.mcus++;
	}

	for (int k = 0; k < EXT_N; k++) {
		if (st.marker) break;
		if (st.ptr > cfg.base + cfg.eoiPos - WALK_TAIL_MARGIN) break;
		LogEntry e;
		e.pos = WalkPos(cfg, st);
		memcpy(e.pred, lastDc, sizeof(e.pred));
		w.tail.push_back(e);
		if (!WalkMCU(cfg, st, lastDc)) break;
	}
	memcpy(w.predEnd, lastDc, sizeof(w.predEnd));
	w.walked = true;
	w.alignUsed = o;
	return true;
}

static bool MatchOverlap(const std::vector<LogEntry>& prevTail, const std::vector<LogEntry>& myHead,
	int& matchPrevIdx, int& matchMyIdx) {
	matchPrevIdx = matchMyIdx = -1;
	if (prevTail.empty() || myHead.empty()) return false;
	for (size_t a = 0; a < myHead.size(); a++) {
		for (size_t b = 0; b < prevTail.size(); b++) {
			if (myHead[a].pos != prevTail[b].pos) continue;
			size_t run = min(prevTail.size() - b, myHead.size() - a);
			bool ok = true;
			for (size_t k = 1; k < run && ok; k++) {
				for (int c = 0; c < MAX_COMPS_IN_SCAN && ok; c++) {
					if ((myHead[a + k].pred[c] - myHead[a].pred[c]) !=
						(prevTail[b + k].pred[c] - prevTail[b].pred[c])) {
						ok = false;
					}
				}
			}
			if (ok && run >= 8) {
				matchPrevIdx = static_cast<int>(b);
				matchMyIdx = static_cast<int>(a);
				return true;
			}
			if (!ok) return false;
		}
	}
	return false;
}

static void ExtractWalkerConf(PrescanCtx& ctx, const ScanInfo& si, WalkerConf& cfg) {
	cfg.base = si.fileBase;
	cfg.sosEnd = si.sosEnd;
	cfg.eoiPos = si.eoiPos;
	cfg.mcusPerRow = si.mcusPerRow;
	cfg.blocksInMCU = ctx.cinfo.blocks_in_MCU;
	huff_entropy_decoder_* hd = reinterpret_cast<huff_entropy_decoder_*>(ctx.cinfo.entropy);
	memset(cfg.blockComp, 0, sizeof(cfg.blockComp));
	for (int table = 0; table < NUM_HUFF_TBLS; ++table) {
		CopyDerivedTbl(cfg.dcTbl[table], hd->dc_derived_tbls[table]);
		CopyDerivedTbl(cfg.acTbl[table], hd->ac_derived_tbls[table], true);
	}
	for (int b = 0; b < cfg.blocksInMCU; b++) {
		cfg.blockComp[b] = static_cast<unsigned char>(ctx.cinfo.MCU_membership[b]);
		cfg.dcNeeded[b] = (hd->dc_needed[b] != FALSE);
		cfg.acNeeded[b] = (hd->ac_needed[b] != FALSE);
		const jpeg_component_info* component = ctx.cinfo.cur_comp_info[cfg.blockComp[b]];
		cfg.dcIndex[b] = (unsigned char)component->dc_tbl_no;
		cfg.acIndex[b] = (unsigned char)component->ac_tbl_no;
	}
}

static bool SpeculativeWalk(const WalkerConf& cfg, ScanInfo& si, int nSlices) {
	const long rangeStart = cfg.sosEnd;
	const long rangeEnd = cfg.eoiPos - WALK_TAIL_MARGIN;
	const long range = rangeEnd - rangeStart;
	if (range < 4 * 1024 * 1024 || nSlices > MAX_SLICES_CHAIN) return false;
	while (nSlices > 2 && range / nSlices < 512 * 1024) nSlices--;

	std::vector<long> splits(nSlices + 1);
	for (int i = 0; i <= nSlices; i++) {
		splits[i] = rangeStart + static_cast<int64_t>(range) * i / nSlices;
	}
	splits[0] = rangeStart;
	splits[nSlices] = rangeEnd;

	std::vector<SliceResult> work(nSlices);

	// Phase A: Concurrent slice walks
	{
		std::vector<std::thread> ths;
		for (int i = 0; i < nSlices; i++) {
			ths.emplace_back([&, i]() {
				long B = (i == 0) ? cfg.sosEnd : splits[i];
				if (i == 0) {
					WalkSlice(cfg, B, splits[1], 0, work[0]);
					return;
				}
				std::pair<int64_t, int> rank[8];
				for (int o = 0; o < 8; o++) {
					WalkState cs;
					if (!BuildCandidate(cfg, B, o, cs)) {
						rank[o] = { _I64_MAX / 2, o };
						continue;
					}
					rank[o] = { WalkScoreAlignment(cfg, cs), o };
				}
				std::sort(rank, rank + 8);
				for (int attempt = 0; attempt < 3; attempt++) {
					if (rank[attempt].first >= _I64_MAX / 2) break;
					if (WalkSlice(cfg, B, splits[i + 1], rank[attempt].second, work[i])) {
						work[i].rankAlign[0] = rank[attempt].second;
						int n = 1;
						for (int r = attempt + 1; r < 8 && n < 3; r++) {
							if (rank[r].first < _I64_MAX / 2) {
								work[i].rankAlign[n++] = rank[r].second;
							}
						}
						return;
					}
				}
			});
		}
		for (auto& t : ths) t.join();
	}

	// Phase B: Chain verification and DC resolution
	for (int i = 0; i < nSlices; i++) {
		if (!work[i].walked) return false;
	}

	int64_t A[MAX_SLICES_CHAIN];
	int P[MAX_SLICES_CHAIN][MAX_COMPS_IN_SCAN];
	A[0] = 0;
	memset(P[0], 0, sizeof(P[0]));

	for (int i = 1; i < nSlices; i++) {
		int b = -1, a = -1;
		int retry = 0;
		while (!MatchOverlap(work[i - 1].tail, work[i].head, b, a)) {
			retry++;
			if (retry >= 3 || work[i].rankAlign[retry] < 0) return false;
			if (!WalkSlice(cfg, splits[i], splits[i + 1], work[i].rankAlign[retry], work[i])) {
				continue;
			}
		}
		A[i] = A[i - 1] + work[i - 1].mcus + (b - a);
		for (int c = 0; c < MAX_COMPS_IN_SCAN; c++) {
			P[i][c] = P[i - 1][c] + work[i - 1].tail[b].pred[c] - work[i].head[a].pred[c];
		}
	}

	const int p = cfg.mcusPerRow;
	int availCount = 0;
	for (int i = 0; i < nSlices; i++) {
		const auto& sn = work[i].snaps;
		for (long m = 0; m < work[i].mcus; m++) {
			int64_t g = A[i] + m;
			if (g % p != 0) continue;
			int r = static_cast<int>(g / p);
			if (r < 1 || r >= si.mcuRows) continue;
			// Recover this row boundary from its nearest sparse snapshot.
			// At most 15 MCU walks per row, rather than storing a 64-byte
			// snapshot for every MCU in the entire compressed image.
			const Snap& snapshot = sn[m / SNAP_INTERVAL];
			WalkState state = snapshot.st;
			int pred[MAX_COMPS_IN_SCAN];
			memcpy(pred, snapshot.pred, sizeof(pred));
			for (int j = 0; j < m % SNAP_INTERVAL; ++j) {
				if (!WalkMCU(cfg, state, pred)) return false;
			}
			RowState& rs = si.rowStates[r];
			rs.next_input_byte = state.ptr;
			rs.get_buffer = state.get_buffer;
			rs.bits_left = state.bits_left;
			for (int c = 0; c < MAX_COMPS_IN_SCAN; c++) {
				rs.last_dc[c] = P[i][c] + pred[c];
			}
			rs.unread_marker = 0;
			availCount++;
		}
	}
	return (availCount >= 2);
}

// Build a standalone 1-component progressive JPEG stream for component target_comp_id
static std::vector<unsigned char> buildCompProgressiveStream(const unsigned char* buf, size_t sz, int target_comp_id, int& comp_w, int& comp_h) {
	std::vector<unsigned char> out;
	out.reserve(sz);
	out.push_back(0xFF);
	out.push_back(0xD8);

	size_t i = 2;
	int full_w = 0, full_h = 0, max_h = 1, max_v = 1;
	int target_h = 1, target_v = 1, qtable = 0, precision = 8;

	// Scan for SOF2 geometry
	while (i < sz - 1) {
		if (buf[i] != 0xFF) { i++; continue; }
		unsigned char m = buf[i + 1];
		if (m == 0xD8 || (m >= 0xD0 && m <= 0xD7) || m == 0x01) { i += 2; continue; }
		if (m == 0xD9) break;
		size_t len = (static_cast<size_t>(buf[i + 2]) << 8) | buf[i + 3];
		if (m == 0xC2) { // SOF2
			precision = buf[i + 4];
			full_h = (static_cast<int>(buf[i + 5]) << 8) | buf[i + 6];
			full_w = (static_cast<int>(buf[i + 7]) << 8) | buf[i + 8];
			int num_comps = buf[i + 9];
			for (int c = 0; c < num_comps; c++) {
				int cid = buf[i + 10 + c * 3];
				int hs = buf[i + 10 + c * 3 + 1] >> 4;
				int vs = buf[i + 10 + c * 3 + 1] & 0x0F;
				if (hs > max_h) max_h = hs;
				if (vs > max_v) max_v = vs;
				if (cid == target_comp_id) {
					target_h = hs;
					target_v = vs;
					qtable = buf[i + 10 + c * 3 + 2];
				}
			}
			break;
		}
		i += 2 + len;
	}

	comp_w = (full_w * target_h + max_h - 1) / max_h;
	comp_h = (full_h * target_v + max_v - 1) / max_v;

	// Extract table and scan payload for target component
	i = 2;
	while (i < sz - 1) {
		if (buf[i] != 0xFF) { i++; continue; }
		unsigned char m = buf[i + 1];
		if (m == 0xD8 || (m >= 0xD0 && m <= 0xD7) || m == 0x01) { i += 2; continue; }
		if (m == 0xD9) break;

		size_t len = (static_cast<size_t>(buf[i + 2]) << 8) | buf[i + 3];
		size_t seg_total = 2 + len;

		if (m == 0xDB || m == 0xDD) { // DQT / DRI
			out.insert(out.end(), buf + i, buf + i + seg_total);
		} else if (m == 0xC2) { // SOF2
			out.push_back(0xFF);
			out.push_back(0xC2);
			out.push_back(0x00);
			out.push_back(0x0B); // length 11
			out.push_back(static_cast<unsigned char>(precision));
			out.push_back(static_cast<unsigned char>(comp_h >> 8));
			out.push_back(static_cast<unsigned char>(comp_h & 0xFF));
			out.push_back(static_cast<unsigned char>(comp_w >> 8));
			out.push_back(static_cast<unsigned char>(comp_w & 0xFF));
			out.push_back(1); // 1 component
			out.push_back(1); // component ID 1
			out.push_back(0x11); // 1x1 sampling
			out.push_back(static_cast<unsigned char>(qtable));
		} else if (m == 0xC4) { // DHT
			out.insert(out.end(), buf + i, buf + i + seg_total);
		} else if (m == 0xDA) { // SOS
			int num_comps = buf[i + 4];
			bool match = false;
			int dc_tbl = 0, ac_tbl = 0;
			for (int c = 0; c < num_comps; c++) {
				int cid = buf[i + 5 + c * 2];
				if (cid == target_comp_id) {
					match = true;
					dc_tbl = buf[i + 5 + c * 2 + 1] >> 4;
					ac_tbl = buf[i + 5 + c * 2 + 1] & 0x0F;
					break;
				}
			}

			size_t d_off = i + seg_total;
			size_t next_m = d_off;
			while (next_m < sz - 1) {
				if (buf[next_m] == 0xFF && buf[next_m + 1] != 0x00 && !(buf[next_m + 1] >= 0xD0 && buf[next_m + 1] <= 0xD7)) {
					break;
				}
				next_m++;
			}

			if (match) {
				out.push_back(0xFF);
				out.push_back(0xDA);
				out.push_back(0x00);
				out.push_back(0x08);
				out.push_back(1);
				out.push_back(1);
				out.push_back(static_cast<unsigned char>((dc_tbl << 4) | ac_tbl));
				out.push_back(buf[i + 5 + num_comps * 2]);
				out.push_back(buf[i + 5 + num_comps * 2 + 1]);
				out.push_back(buf[i + 5 + num_comps * 2 + 2]);
				out.insert(out.end(), buf + d_off, buf + next_m);
			}
			i = next_m;
			continue;
		}
		i += seg_total;
	}

	out.push_back(0xFF);
	out.push_back(0xD9);
	return out;
}

// Decode single grayscale plane
static bool decodePlane(const unsigned char* stream, size_t stream_sz, int width, int height, unsigned char* plane) {
	jpeg_decompress_struct cinfo;
	ErrMgr err;
	cinfo.err = jpeg_std_error(&err.pub);
	err.pub.error_exit = error_exit;
	err.pub.emit_message = output_message;
	if (setjmp(err.jmp)) {
		jpeg_destroy_decompress(&cinfo);
		return false;
	}

	jpeg_create_decompress(&cinfo);
	jpeg_mem_src(&cinfo, stream, stream_sz);
	if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
		jpeg_destroy_decompress(&cinfo);
		return false;
	}

	cinfo.out_color_space = JCS_GRAYSCALE;
	cinfo.dct_method = JDCT_IFAST;
	cinfo.do_fancy_upsampling = FALSE;
	cinfo.dither_mode = JDITHER_NONE;

	jpeg_start_decompress(&cinfo);

	const int CHUNK = 128;
	JSAMPROW row_ptrs[CHUNK];
	while (cinfo.output_scanline < cinfo.output_height) {
		int start = cinfo.output_scanline;
		int lines = min(CHUNK, static_cast<int>(cinfo.output_height - cinfo.output_scanline));
		for (int r = 0; r < lines; r++) {
			row_ptrs[r] = plane + static_cast<size_t>(start + r) * width;
		}
		jpeg_read_scanlines(&cinfo, row_ptrs, lines);
	}

	jpeg_finish_decompress(&cinfo);
	jpeg_destroy_decompress(&cinfo);
	return true;
}

// Progressive entropy is decoded once. Output workers borrow its completed,
// fully resident coefficient arrays instead of decoding the scans again or
// allocating another full set of DCT coefficients per worker.
struct BorrowedCoefficients {
	jvirt_barray_ptr* arrays;
	int components;
	int next = 0;
};

static jvirt_barray_ptr BorrowCoefficientArray(j_common_ptr common, int,
	boolean, JDIMENSION, JDIMENSION, JDIMENSION) {
	auto* borrowed = static_cast<BorrowedCoefficients*>(common->client_data);
	if (borrowed->next >= borrowed->components) return nullptr;
	return borrowed->arrays[borrowed->next++];
}

static bool OutputProgressiveBand(const unsigned char* buf, size_t sz,
	jpeg_decompress_struct& parent, jvirt_barray_ptr* arrays,
	int first, int last, unsigned char* out, size_t pitch) {
	jpeg_decompress_struct cinfo = {};
	ErrMgr err;
	cinfo.err = jpeg_std_error(&err.pub);
	err.pub.error_exit = error_exit;
	err.pub.emit_message = output_message;
	if (setjmp(err.jmp)) { jpeg_destroy_decompress(&cinfo); return false; }
	jpeg_create_decompress(&cinfo);
	jpeg_mem_src(&cinfo, buf, (unsigned long)sz);
	if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
		jpeg_destroy_decompress(&cinfo); return false;
	}
	BorrowedCoefficients borrowed = { arrays, parent.num_components };
	cinfo.client_data = &borrowed;
	cinfo.mem->request_virt_barray = BorrowCoefficientArray;
	cinfo.buffered_image = TRUE;
	cinfo.out_color_space = JCS_EXT_BGR;
	cinfo.dct_method = JDCT_IFAST;
	cinfo.do_fancy_upsampling = FALSE;
	cinfo.dither_mode = JDITHER_NONE;
	jpeg_start_decompress(&cinfo);
	cinfo.inputctl->eoi_reached = TRUE;
	cinfo.input_scan_number = parent.input_scan_number;
	cinfo.input_iMCU_row = cinfo.total_iMCU_rows;
	cinfo.coef_bits = parent.coef_bits;
	jpeg_start_output(&cinfo, parent.input_scan_number);
	if (jpeg_skip_scanlines(&cinfo, first) != (JDIMENSION)first) {
		jpeg_destroy_decompress(&cinfo); return false;
	}
	JSAMPROW rows[16];
	while ((int)cinfo.output_scanline < last) {
		int start = (int)cinfo.output_scanline;
		int count = min(16, last-start);
		for (int r = 0; r < count; ++r) rows[r] = out + (size_t)(start+r)*pitch;
		if (!jpeg_read_scanlines(&cinfo, rows, count)) {
			jpeg_destroy_decompress(&cinfo); return false;
		}
	}
	jpeg_destroy_decompress(&cinfo);
	return true;
}

static const uint8_t kProgNaturalOrder[64] = {
	 0,  1,  8, 16,  9,  2,  3, 10,
	17, 24, 32, 25, 18, 11,  4,  5,
	12, 19, 26, 33, 40, 48, 41, 34,
	27, 20, 13,  6,  7, 14, 21, 28,
	35, 42, 49, 56, 57, 50, 43, 36,
	29, 22, 15, 23, 30, 37, 44, 51,
	58, 59, 52, 45, 38, 31, 39, 46,
	53, 60, 61, 54, 47, 55, 62, 63
};

struct ProgFastHuff {
	static constexpr int FAST_BITS = 12;
	uint16_t fast[1 << FAST_BITS];
	int32_t maxcode[18];
	int32_t valoffset[18];
	uint8_t huffval[256];
	bool valid = false;

	void Build(const uint8_t bits[17], const uint8_t* vals) {
		valid = true;
		uint32_t huffsize[257], huffcode[257];
		int p = 0;
		for (int l = 1; l <= 16; l++) {
			for (int i = 0; i < bits[l]; i++) huffsize[p++] = l;
		}
		huffsize[p] = 0;
		if (p > 256) { valid = false; return; }
		memcpy(huffval, vals, p);
		uint32_t code = 0;
		int si = (int)huffsize[0];
		p = 0;
		while (huffsize[p]) {
			while ((int)huffsize[p] == si) {
				huffcode[p++] = code;
				code++;
			}
			code <<= 1;
			si++;
		}
		p = 0;
		for (int l = 1; l <= 16; l++) {
			if (bits[l]) {
				valoffset[l] = p - (int32_t)huffcode[p];
				p += bits[l];
				maxcode[l] = (int32_t)huffcode[p - 1];
			} else {
				valoffset[l] = 0;
				maxcode[l] = -1;
			}
		}
		maxcode[17] = 0x7FFFFFFF;
		memset(fast, 0, sizeof(fast));
		p = 0;
		for (int l = 1; l <= FAST_BITS; l++) {
			int cnt = bits[l], shift = FAST_BITS - l;
			for (int i = 0; i < cnt; i++, p++) {
				uint32_t c = huffcode[p] << shift;
				uint16_t entry = (uint16_t)((l << 8) | huffval[p]);
				uint32_t fill = 1u << shift;
				for (uint32_t j = 0; j < fill; j++) fast[c + j] = entry;
			}
		}
	}
};

struct ProgParsedScan {
	size_t dataStart, dataEnd;
	int ns, compIdx[4], dcTbl[4], acTbl[4], ss, se, ah, al, dri;
	ProgFastHuff dc[4], ac[4];
};
struct ProgCompInfo { int id, h, v, wb, hb, bpr, rowBlocks; };
struct ProgMeta {
	int w, h, comps, max_h, max_v, mcu_cols, mcu_rows;
	ProgCompInfo ci[4];
	std::vector<ProgParsedScan> scans;
};

#define PJ_REFILL_SLOW() do { \
	while (bn < 40) { \
		if (ptr >= end || hitM) { bb <<= 8; bn += 8; continue; } \
		uint8_t b_ = *ptr++; \
		if (b_ == 0xFF) { \
			if (ptr < end) { \
				uint8_t m_ = *ptr; \
				if (m_ == 0x00) ptr++; \
				else { ptr--; hitM = true; bb <<= 8; bn += 8; continue; } \
			} \
		} \
		bb = (bb << 8) | b_; bn += 8; \
	} \
} while(0)

#define PJ_ENSURE32() do { \
	if (bn < 32) { \
		if (!hitM && ptr + 8 <= end) { \
			uint64_t raw_ = *(const uint64_t*)ptr; \
			if (((~raw_ - 0x0101010101010101ULL) & raw_ & 0x8080808080808080ULL) == 0) { \
				uint64_t be_ = _byteswap_uint64(raw_); \
				int need_ = (64 - bn) & ~7; \
				bb = (bb << need_) | (be_ >> (64 - need_)); \
				bn += need_; ptr += (need_ >> 3); \
			} else { PJ_REFILL_SLOW(); } \
		} else { PJ_REFILL_SLOW(); } \
	} \
} while(0)

#define PJ_DECODE_HUFF(sym, tbl) do { \
	PJ_ENSURE32(); \
	uint32_t idx_ = (uint32_t)(bb >> (bn - ProgFastHuff::FAST_BITS)) & ((1 << ProgFastHuff::FAST_BITS) - 1); \
	uint16_t e_ = (tbl).fast[idx_]; \
	if (e_) { bn -= (e_ >> 8); (sym) = e_ & 0xFF; } \
	else { \
		int l_ = ProgFastHuff::FAST_BITS + 1; \
		int32_t c_ = (int32_t)((bb >> (bn - l_)) & ((1 << l_) - 1)); \
		while (c_ > (tbl).maxcode[l_]) { l_++; c_ = (int32_t)((bb >> (bn - l_)) & ((1 << l_) - 1)); } \
		bn -= l_; \
		(sym) = (l_ > 16) ? 0 : (tbl).huffval[(c_ + (tbl).valoffset[l_]) & 0xFF]; \
	} \
} while(0)

__forceinline int ProgHuffExtend(int x, int s) {
	int vt = (-1 << s) + 1;
	return x < (1 << (s - 1)) ? (x + vt) : x;
}

static bool ParseProgMeta(const uint8_t* buf, size_t sz, ProgMeta& pd) {
	ProgFastHuff dc[4], ac[4];
	int dri = 0;
	pd = ProgMeta{};
	size_t i = 2;
	while (i < sz - 1) {
		if (buf[i] != 0xFF) { i++; continue; }
		while (i < sz && buf[i] == 0xFF) i++;
		if (i >= sz) break;
		uint8_t m = buf[i++];
		if (m == 0xD8 || (m >= 0xD0 && m <= 0xD7) || m == 0x01) continue;
		if (m == 0xD9) break;
		if (i + 2 > sz) return false;
		uint16_t L = (buf[i] << 8) | buf[i + 1];
		if (L < 2 || i + L > sz) return false;
		const uint8_t* p = buf + i + 2;
		size_t plen = L - 2;
		if (m == 0xC2) {
			if (plen < 6 || p[0] != 8) return false;
			pd.h = (p[1] << 8) | p[2];
			pd.w = (p[3] << 8) | p[4];
			pd.comps = p[5];
			if (pd.comps != 3 || plen < (size_t)(6 + 3 * pd.comps)) return false;
			for (int c = 0; c < pd.comps; c++) {
				pd.ci[c].id = p[6 + c * 3];
				pd.ci[c].h = p[6 + c * 3 + 1] >> 4;
				pd.ci[c].v = p[6 + c * 3 + 1] & 15;
				if (pd.ci[c].h < 1 || pd.ci[c].h > 4 || pd.ci[c].v < 1 || pd.ci[c].v > 4) return false;
				pd.max_h = max(pd.max_h, pd.ci[c].h);
				pd.max_v = max(pd.max_v, pd.ci[c].v);
			}
		} else if (m == 0xC0 || m == 0xC1 || m == 0xC3 || m == 0xC9 || m == 0xCA || m == 0xCB) {
			return false; // Non-SOF2 or arithmetic
		} else if (m == 0xDD) {
			if (plen < 2) return false;
			dri = (p[0] << 8) | p[1];
		} else if (m == 0xC4) {
			size_t off = 0;
			while (off + 17 <= plen) {
				int tc = p[off] >> 4, th = p[off] & 15;
				off++;
				if (th >= 4 || tc > 1) return false;
				uint8_t bits[17]{};
				int sum = 0;
				for (int k = 1; k <= 16; k++) { bits[k] = p[off++]; sum += bits[k]; }
				if (off + sum > plen) return false;
				if (tc == 0) dc[th].Build(bits, p + off);
				else ac[th].Build(bits, p + off);
				off += sum;
			}
		} else if (m == 0xDA) {
			if (plen < 1) return false;
			ProgParsedScan sc{};
			sc.ns = p[0];
			if (sc.ns < 1 || sc.ns > 3 || plen < (size_t)(4 + 2 * sc.ns)) return false;
			for (int j = 0; j < sc.ns; j++) {
				int cid = p[1 + 2 * j], idx = -1;
				for (int c = 0; c < pd.comps; c++) if (pd.ci[c].id == cid) idx = c;
				if (idx < 0) return false;
				sc.compIdx[j] = idx;
				sc.dcTbl[j] = p[2 + 2 * j] >> 4;
				sc.acTbl[j] = p[2 + 2 * j] & 15;
			}
			sc.ss = p[1 + 2 * sc.ns];
			sc.se = p[2 + 2 * sc.ns];
			sc.ah = p[3 + 2 * sc.ns] >> 4;
			sc.al = p[3 + 2 * sc.ns] & 15;
			sc.dri = dri;
			if (sc.ss > sc.se || sc.se > 63 || sc.ah > 13 || sc.al > 13) return false;
			if (sc.ss == 0 && sc.se != 0) return false;
			if (sc.ss >= 1 && sc.ns != 1) return false;
			for (int j = 0; j < sc.ns; j++) {
				if (sc.ss == 0) {
					if (sc.ah == 0 && (sc.dcTbl[j] >= 4 || !dc[sc.dcTbl[j]].valid)) return false;
				} else {
					if (sc.acTbl[j] >= 4 || !ac[sc.acTbl[j]].valid) return false;
				}
			}
			for (int k = 0; k < 4; k++) { sc.dc[k] = dc[k]; sc.ac[k] = ac[k]; }
			sc.dataStart = i + L;
			size_t n = sc.dataStart;
			while (n < sz - 1) {
				const uint8_t* ffp = (const uint8_t*)memchr(buf + n, 0xFF, sz - 1 - n);
				if (!ffp) { n = sz; break; }
				n = (size_t)(ffp - buf);
				if (buf[n + 1] != 0x00 && !(buf[n + 1] >= 0xD0 && buf[n + 1] <= 0xD7)) break;
				n += 2;
			}
			sc.dataEnd = n;
			pd.scans.push_back(std::move(sc));
			i = n;
			continue;
		}
		i += L;
	}
	if (pd.w <= 0 || pd.h <= 0 || pd.scans.empty()) return false;
	pd.mcu_cols = (pd.w + pd.max_h * 8 - 1) / (pd.max_h * 8);
	pd.mcu_rows = (pd.h + pd.max_v * 8 - 1) / (pd.max_v * 8);
	for (int c = 0; c < pd.comps; c++) {
		pd.ci[c].wb = (int)(((int64_t)pd.w * pd.ci[c].h + pd.max_h * 8 - 1) / (pd.max_h * 8));
		pd.ci[c].hb = (int)(((int64_t)pd.h * pd.ci[c].v + pd.max_v * 8 - 1) / (pd.max_v * 8));
		pd.ci[c].bpr = pd.mcu_cols * pd.ci[c].h;
		pd.ci[c].rowBlocks = pd.mcu_rows * pd.ci[c].v;
	}
	return true;
}

static void DecodeProgDCScan(const uint8_t* buf, const ProgParsedScan& sc, const ProgMeta& pd, int16_t* dcOut[3]) {
	const uint8_t* ptr = buf + sc.dataStart;
	const uint8_t* end = buf + sc.dataEnd;
	uint64_t bb = 0; int bn = 0; bool hitM = false;
	int lastDC[3]{};
	int restarts = sc.dri, p1 = 1 << sc.al;
	auto handleRst = [&]() {
		while (ptr + 1 < end) {
			if (ptr[0] == 0xFF) {
				uint8_t m = ptr[1];
				if (m >= 0xD0 && m <= 0xD7) { ptr += 2; bb = 0; bn = 0; hitM = false; return; }
				if (m == 0x00) { ptr += 2; continue; }
				return;
			}
			ptr++;
		}
	};
	if (sc.ns == 1) {
		int c = sc.compIdx[0], wb = pd.ci[c].wb, hb = pd.ci[c].hb, bpr = pd.ci[c].bpr;
		const auto& tbl = sc.dc[sc.dcTbl[0]];
		int16_t* dst = dcOut[c];
		for (int y = 0; y < hb; y++) {
			int16_t* row = dst + (size_t)y * bpr;
			for (int x = 0; x < wb; x++) {
				if (sc.dri && restarts == 0) { handleRst(); lastDC[c] = 0; restarts = sc.dri; }
				if (sc.ah == 0) {
					int s; PJ_DECODE_HUFF(s, tbl);
					if (s) { PJ_ENSURE32(); bn -= s; int r = (int)((bb >> bn) & ((1ULL << s) - 1)); s = ProgHuffExtend(r, s); }
					lastDC[c] += s;
					row[x] = (int16_t)(lastDC[c] << sc.al);
				} else {
					PJ_ENSURE32(); bn--;
					if ((bb >> bn) & 1) row[x] |= p1;
				}
				if (sc.dri) restarts--;
			}
		}
	} else {
		for (int my = 0; my < pd.mcu_rows; my++) {
			for (int mx = 0; mx < pd.mcu_cols; mx++) {
				if (sc.dri && restarts == 0) { handleRst(); lastDC[0] = lastDC[1] = lastDC[2] = 0; restarts = sc.dri; }
				for (int j = 0; j < sc.ns; j++) {
					int c = sc.compIdx[j];
					const auto& tbl = sc.dc[sc.dcTbl[j]];
					int hs = pd.ci[c].h, vs = pd.ci[c].v, bpr = pd.ci[c].bpr;
					int16_t* base = dcOut[c] + (size_t)my * vs * bpr + mx * hs;
					for (int vy = 0; vy < vs; vy++) {
						int16_t* row = base + (size_t)vy * bpr;
						for (int hx = 0; hx < hs; hx++) {
							if (sc.ah == 0) {
								int s; PJ_DECODE_HUFF(s, tbl);
								if (s) { PJ_ENSURE32(); bn -= s; int r = (int)((bb >> bn) & ((1ULL << s) - 1)); s = ProgHuffExtend(r, s); }
								lastDC[c] += s;
								row[hx] = (int16_t)(lastDC[c] << sc.al);
							} else {
								PJ_ENSURE32(); bn--;
								if ((bb >> bn) & 1) row[hx] |= p1;
							}
						}
					}
				}
				if (sc.dri) restarts--;
			}
		}
	}
}

static void DecodeProgACScan(const uint8_t* buf, const ProgParsedScan& sc, const ProgCompInfo& ci,
							 int16_t* __restrict blocks, uint64_t* __restrict nzMasks) {
	const uint8_t* ptr = buf + sc.dataStart;
	const uint8_t* end = buf + sc.dataEnd;
	uint64_t bb = 0; int bn = 0; bool hitM = false;
	const ProgFastHuff tbl = sc.ac[sc.acTbl[0]];
	const int wb = ci.wb, hb = ci.hb, bpr = ci.bpr, Ss = sc.ss, Se = sc.se, Al = sc.al;
	uint32_t eobrun = 0;
	int restarts = sc.dri;
	auto handleRst = [&]() {
		while (ptr + 1 < end) {
			if (ptr[0] == 0xFF) {
				uint8_t m = ptr[1];
				if (m >= 0xD0 && m <= 0xD7) { ptr += 2; bb = 0; bn = 0; hitM = false; return; }
				if (m == 0x00) { ptr += 2; continue; }
				return;
			}
			ptr++;
		}
	};
	const uint64_t seMask = (Se >= 63) ? ~0ULL : ((1ULL << (Se + 1)) - 1);
	const uint64_t fullBand = seMask ^ ((1ULL << Ss) - 1);

	if (sc.ah == 0) {
		for (int y = 0; y < hb; y++) {
			size_t rowOff = (size_t)y * bpr;
			for (int x = 0; x < wb; x++) {
				if (sc.dri && restarts == 0) { handleRst(); eobrun = 0; restarts = sc.dri; }
				if (eobrun > 0) {
					eobrun--;
				} else {
					int16_t* blk = blocks + (rowOff + x) * 64;
					uint64_t nz = nzMasks[rowOff + x];
					for (int k = Ss; k <= Se; k++) {
						int s; PJ_DECODE_HUFF(s, tbl);
						int r = s >> 4; s &= 15;
						if (s) {
							k += r;
							if (bn < s) PJ_ENSURE32();
							bn -= s;
							int bits = (int)((bb >> bn) & ((1ULL << s) - 1));
							int val = ProgHuffExtend(bits, s);
							if (k <= Se) { blk[kProgNaturalOrder[k]] = (int16_t)(val << Al); nz |= (1ULL << k); }
						} else if (r == 15) {
							k += 15;
						} else {
							eobrun = 1u << r;
							if (r) { if (bn < r) PJ_ENSURE32(); bn -= r; eobrun += (uint32_t)((bb >> bn) & ((1ULL << r) - 1)); }
							eobrun--;
							break;
						}
					}
					nzMasks[rowOff + x] = nz;
				}
				if (sc.dri) restarts--;
			}
		}
	} else {
		const int16_t p1 = (int16_t)(1 << Al), m1 = (int16_t)((-1) << Al);
		for (int y = 0; y < hb; y++) {
			size_t rowOff = (size_t)y * bpr;
			for (int x = 0; x < wb; x++) {
				if (sc.dri && restarts == 0) { handleRst(); eobrun = 0; restarts = sc.dri; }
				size_t idx = rowOff + x;
				uint64_t nz = nzMasks[idx];
				if (eobrun > 0) {
					uint64_t refMask = nz & fullBand;
					if (refMask) {
						int16_t* blk = blocks + idx * 64;
						int cnt = (int)__popcnt64(refMask);
						if (bn < cnt && cnt <= 32) PJ_ENSURE32();
						while (refMask) {
							unsigned long pos; _BitScanForward64(&pos, refMask); refMask &= refMask - 1;
							if (bn == 0) PJ_ENSURE32();
							bn--;
							if ((bb >> bn) & 1) { int16_t& c = blk[kProgNaturalOrder[pos]]; c += (c >= 0) ? p1 : m1; }
						}
					}
					eobrun--;
					if (sc.dri) restarts--;
					continue;
				}
				int16_t* blk = blocks + idx * 64;
				int k = Ss;
				while (k <= Se) {
					int s; PJ_DECODE_HUFF(s, tbl);
					int r = s >> 4; s &= 15;
					int16_t newVal = 0;
					if (s) {
						if (bn == 0) PJ_ENSURE32();
						bn--;
						newVal = ((bb >> bn) & 1) ? p1 : m1;
					} else if (r != 15) {
						eobrun = 1u << r;
						if (r) { if (bn < r) PJ_ENSURE32(); bn -= r; eobrun += (uint32_t)((bb >> bn) & ((1ULL << r) - 1)); }
						break;
					}
					uint64_t suf = seMask & (~0ULL << k);
					uint64_t zeros = (~nz) & suf;
					for (int sk = 0; sk < r && zeros; sk++) zeros &= zeros - 1;
					int kTarget = zeros ? (int)_tzcnt_u64(zeros) : (Se + 1);
					uint64_t upMask = (kTarget >= 64) ? ~0ULL : ((1ULL << kTarget) - 1);
					uint64_t refMask = nz & suf & upMask;
					if (refMask) {
						int cnt = (int)__popcnt64(refMask);
						if (bn < cnt && cnt <= 32) PJ_ENSURE32();
						while (refMask) {
							unsigned long pos; _BitScanForward64(&pos, refMask); refMask &= refMask - 1;
							if (bn == 0) PJ_ENSURE32();
							bn--;
							if ((bb >> bn) & 1) { int16_t& c = blk[kProgNaturalOrder[pos]]; c += (c >= 0) ? p1 : m1; }
						}
					}
					if (s && kTarget <= Se) {
						blk[kProgNaturalOrder[kTarget]] = newVal;
						nz |= (1ULL << kTarget);
					}
					k = kTarget + 1;
				}
				nzMasks[idx] = nz;
				if (eobrun > 0) {
					if (k <= Se) {
						uint64_t refMask = nz & seMask & (~0ULL << k);
						if (refMask) {
							int cnt = (int)__popcnt64(refMask);
							if (bn < cnt && cnt <= 32) PJ_ENSURE32();
							while (refMask) {
								unsigned long pos; _BitScanForward64(&pos, refMask); refMask &= refMask - 1;
								if (bn == 0) PJ_ENSURE32();
								bn--;
								if ((bb >> bn) & 1) { int16_t& c = blk[kProgNaturalOrder[pos]]; c += (c >= 0) ? p1 : m1; }
							}
						}
					}
					eobrun--;
				}
				if (sc.dri) restarts--;
			}
		}
	}
}

#undef PJ_DECODE_HUFF
#undef PJ_ENSURE32
#undef PJ_REFILL_SLOW

struct ProgFlatHolder {
	JBLOCKROW* rowPtrs = nullptr;
};
struct ProgHookClient {
	ProgFlatHolder holders[3];
	int nextReq = 0;
};
static jvirt_barray_ptr ProgHookRequestBarray(j_common_ptr common, int, boolean, JDIMENSION, JDIMENSION, JDIMENSION) {
	auto* hc = static_cast<ProgHookClient*>(common->client_data);
	if (hc->nextReq >= 3) return nullptr;
	return reinterpret_cast<jvirt_barray_ptr>(&hc->holders[hc->nextReq++]);
}
static void ProgHookRealizeArrays(j_common_ptr) {}
static JBLOCKARRAY ProgHookAccessBarray(j_common_ptr, jvirt_barray_ptr ptr, JDIMENSION startRow, JDIMENSION, boolean) {
	auto* h = reinterpret_cast<ProgFlatHolder*>(ptr);
	return h->rowPtrs + startRow;
}

static bool OutputProgressiveFlatBand(const unsigned char* buf, size_t sz,
	int scanCount, int (*coefBits)[64], JBLOCKROW* const rowPtrs[3],
	int first, int last, unsigned char* out, size_t pitch) {
	jpeg_decompress_struct cinfo = {};
	ErrMgr err;
	cinfo.err = jpeg_std_error(&err.pub);
	err.pub.error_exit = error_exit;
	err.pub.emit_message = output_message;
	if (setjmp(err.jmp)) { jpeg_destroy_decompress(&cinfo); return false; }
	jpeg_create_decompress(&cinfo);
	jpeg_mem_src(&cinfo, buf, (unsigned long)sz);
	if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
		jpeg_destroy_decompress(&cinfo); return false;
	}
	ProgHookClient hc{};
	for (int c = 0; c < 3; c++) hc.holders[c].rowPtrs = rowPtrs[c];
	cinfo.client_data = &hc;
	cinfo.mem->request_virt_barray = ProgHookRequestBarray;
	cinfo.mem->realize_virt_arrays = ProgHookRealizeArrays;
	cinfo.mem->access_virt_barray = ProgHookAccessBarray;
	cinfo.buffered_image = TRUE;
	cinfo.out_color_space = JCS_EXT_BGR;
	cinfo.dct_method = JDCT_IFAST;
	cinfo.do_fancy_upsampling = FALSE;
	cinfo.dither_mode = JDITHER_NONE;
	jpeg_start_decompress(&cinfo);
	cinfo.inputctl->eoi_reached = TRUE;
	cinfo.input_scan_number = scanCount;
	cinfo.input_iMCU_row = cinfo.total_iMCU_rows;
	cinfo.coef_bits = coefBits;
	jpeg_start_output(&cinfo, scanCount);
	if (jpeg_skip_scanlines(&cinfo, first) != (JDIMENSION)first) {
		jpeg_destroy_decompress(&cinfo); return false;
	}
	JSAMPROW rows[16];
	while ((int)cinfo.output_scanline < last) {
		int start = (int)cinfo.output_scanline;
		int count = min(16, last - start);
		for (int r = 0; r < count; ++r) rows[r] = out + (size_t)(start + r) * pitch;
		if (!jpeg_read_scanlines(&cinfo, rows, count)) {
			jpeg_destroy_decompress(&cinfo); return false;
		}
	}
	jpeg_destroy_decompress(&cinfo);
	return true;
}

static unsigned char* TryDecodeProgressiveParallel(const unsigned char* buf, size_t sz,
	int expectedW, int expectedH, int expectedSubsampling, ProgressFn progress, void* user) {
	ProgMeta pd;
	if (!ParseProgMeta(buf, sz, pd) || pd.w != expectedW || pd.h != expectedH || pd.comps != 3) {
		return nullptr;
	}
	std::vector<int> dcScans, acScans[3];
	int coefBits[2][3][64];
	for (int d = 0; d < 2; d++)
		for (int c = 0; c < 3; c++)
			for (int k = 0; k < 64; k++) coefBits[d][c][k] = -1;
	for (int i = 0; i < (int)pd.scans.size(); i++) {
		const auto& sc = pd.scans[i];
		if (sc.ss == 0 && sc.se == 0) {
			dcScans.push_back(i);
			for (int j = 0; j < sc.ns; j++) {
				int c = sc.compIdx[j];
				coefBits[0][c][0] = coefBits[1][c][0] = sc.al;
			}
		} else if (sc.ns == 1 && sc.ss >= 1) {
			int c = sc.compIdx[0];
			acScans[c].push_back(i);
			for (int k = sc.ss; k <= sc.se; k++) coefBits[0][c][k] = coefBits[1][c][k] = sc.al;
		} else {
			return nullptr;
		}
	}

	struct ProgBuffers {
		int16_t* dcOut[3]{};
		int16_t* blocks[3]{};
		uint64_t* nzMasks[3]{};
		~ProgBuffers() {
			for (int c = 0; c < 3; c++) {
				free(dcOut[c]);
				if (blocks[c]) VirtualFree(blocks[c], 0, MEM_RELEASE);
				if (nzMasks[c]) VirtualFree(nzMasks[c], 0, MEM_RELEASE);
			}
		}
	} pbuf;

	std::vector<JBLOCKROW> rowPtrs[3];
	std::atomic<bool> allocOk(true);
	std::thread tDC([&]() {
		for (int c = 0; c < 3; c++) {
			size_t nb = (size_t)pd.ci[c].bpr * pd.ci[c].rowBlocks;
			pbuf.dcOut[c] = (int16_t*)calloc(nb, sizeof(int16_t));
			if (!pbuf.dcOut[c]) { allocOk = false; return; }
		}
		for (int idx : dcScans) DecodeProgDCScan(buf, pd.scans[idx], pd, pbuf.dcOut);
	});
	auto runComp = [&](int c) {
		size_t nb = (size_t)pd.ci[c].bpr * pd.ci[c].rowBlocks;
		pbuf.blocks[c] = (int16_t*)VirtualAlloc(nullptr, nb * 64 * sizeof(int16_t), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
		pbuf.nzMasks[c] = (uint64_t*)VirtualAlloc(nullptr, nb * sizeof(uint64_t), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
		if (!pbuf.blocks[c] || !pbuf.nzMasks[c]) { allocOk = false; return; }
		rowPtrs[c].resize(pd.ci[c].rowBlocks);
		for (int r = 0; r < pd.ci[c].rowBlocks; r++) {
			rowPtrs[c][r] = (JBLOCKROW)(pbuf.blocks[c] + (size_t)r * pd.ci[c].bpr * 64);
		}
		for (int idx : acScans[c]) DecodeProgACScan(buf, pd.scans[idx], pd.ci[c], pbuf.blocks[c], pbuf.nzMasks[c]);
	};
	std::thread tC0(runComp, 0), tC1(runComp, 1), tC2(runComp, 2);
	tDC.join(); tC0.join(); tC1.join(); tC2.join();
	for (int c = 0; c < 3; c++) {
		if (pbuf.nzMasks[c]) {
			VirtualFree(pbuf.nzMasks[c], 0, MEM_RELEASE);
			pbuf.nzMasks[c] = nullptr;
		}
	}
	if (!allocOk.load()) return nullptr;

	size_t pitch = ((size_t)expectedW * 3 + 3) & ~(size_t)3;
	unsigned char* out = new(std::nothrow) unsigned char[pitch * expectedH];
	if (!out) return nullptr;

	const int workers = min(12, (int)ProcessorCount::Available());
	std::atomic<bool> ok(true);
	std::vector<std::thread> threads;
	int mcuHeight = pd.max_v * DCTSIZE;
	int mcuRows = pd.mcu_rows;
	JBLOCKROW* rptrs[3] = { rowPtrs[0].data(), rowPtrs[1].data(), rowPtrs[2].data() };
	const int scanCount = (int)pd.scans.size();

	for (int t = 0; t < workers; ++t) {
		int mr0 = mcuRows * t / workers;
		int mr1 = mcuRows * (t + 1) / workers;
		int first = mr0 * mcuHeight;
		int last = min(expectedH, mr1 * mcuHeight);
		if (first >= last) continue;
		threads.emplace_back([&, mr0, mr1, first, last] {
			for (int c = 0; c < 3; c++) {
				int r0 = mr0 * pd.ci[c].v, r1 = min(pd.ci[c].rowBlocks, mr1 * pd.ci[c].v);
				size_t b0 = (size_t)r0 * pd.ci[c].bpr, b1 = (size_t)r1 * pd.ci[c].bpr;
				int16_t* blk = pbuf.blocks[c];
				const int16_t* dc = pbuf.dcOut[c];
				for (size_t b = b0; b < b1; b++) blk[b * 64] = dc[b];
			}
			if (!OutputProgressiveFlatBand(buf, sz, scanCount, coefBits[0], rptrs, first, last, out, pitch)) ok = false;
		});
	}
	for (auto& thread : threads) thread.join();
	for (int c = 0; c < 3; c++) {
		free(pbuf.dcOut[c]); pbuf.dcOut[c] = nullptr;
		if (pbuf.blocks[c]) { VirtualFree(pbuf.blocks[c], 0, MEM_RELEASE); pbuf.blocks[c] = nullptr; }
	}
	if (!ok) { delete[] out; return nullptr; }
	(void)expectedSubsampling;
	if (progress) progress(user, out, expectedW, expectedH);
	return out;
}

static unsigned char* DecodeProgressiveShared(const unsigned char* buf, size_t sz,
	int& width, int& height, int& subsampling, ProgressFn progress, void* user) {
	jpeg_decompress_struct cinfo = {};
	ErrMgr err;
	cinfo.err = jpeg_std_error(&err.pub);
	err.pub.error_exit = error_exit;
	err.pub.emit_message = output_message;
	if (setjmp(err.jmp)) { jpeg_destroy_decompress(&cinfo); return nullptr; }
	jpeg_create_decompress(&cinfo);
	jpeg_mem_src(&cinfo, buf, (unsigned long)sz);
	if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK || cinfo.num_components != 3 ||
		cinfo.jpeg_color_space != JCS_YCbCr || !cinfo.progressive_mode ||
		(uint64_t)cinfo.image_width*cinfo.image_height < 4*1024*1024) {
		jpeg_destroy_decompress(&cinfo); return nullptr;
	}
	width = cinfo.image_width; height = cinfo.image_height;
	int hs = cinfo.comp_info[0].h_samp_factor, vs = cinfo.comp_info[0].v_samp_factor;
	int hc = cinfo.comp_info[1].h_samp_factor, vc = cinfo.comp_info[1].v_samp_factor;
	subsampling = hc == hs ? (vc == vs ? 0 : 4) : (vc == vs ? (hc*4 == hs ? 5 : 1) : 2);
	if (unsigned char* fastOut = TryDecodeProgressiveParallel(buf, sz, width, height, subsampling, progress, user)) {
		jpeg_destroy_decompress(&cinfo);
		return fastOut;
	}
	jvirt_barray_ptr* arrays = jpeg_read_coefficients(&cinfo);
	if (!arrays) { jpeg_destroy_decompress(&cinfo); return nullptr; }
	size_t pitch = ((size_t)width*3+3)&~(size_t)3;
	unsigned char* out = new(std::nothrow) unsigned char[pitch*height];
	if (!out) { jpeg_destroy_decompress(&cinfo); return nullptr; }
	const int workers = min(8, (int)ProcessorCount::Available());
	std::atomic<bool> ok(true);
	std::vector<std::thread> threads;
	int mcuHeight = cinfo.max_v_samp_factor*DCTSIZE;
	int mcuRows = (height+mcuHeight-1)/mcuHeight;
	for (int t = 0; t < workers; ++t) {
		int first = mcuRows*t/workers*mcuHeight;
		int last = min(height, mcuRows*(t+1)/workers*mcuHeight);
		if (first >= last) continue;
		threads.emplace_back([&,first,last] {
			if (!OutputProgressiveBand(buf,sz,cinfo,arrays,first,last,out,pitch)) ok = false;
		});
	}
	for (auto& thread : threads) thread.join();
	jpeg_destroy_decompress(&cinfo);
	if (!ok) { delete[] out; return nullptr; }
	if (progress) progress(user,out,width,height);
	return out;
}

// Parallel Progressive JPEG Decoder
static unsigned char* DecodeProgressive(const unsigned char* buf, size_t sz, int& width, int& height, int& subsampling,
	ProgressFn progress, void* user) {
	if (buf == nullptr || sz < 64 || buf[0] != 0xFF || buf[1] != 0xD8) return nullptr;
	if (unsigned char* shared = DecodeProgressiveShared(buf,sz,width,height,subsampling,progress,user)) return shared;

	// Scan markers to inspect SOF2 and SOS layout
	size_t i = 2;
	int full_w = 0, full_h = 0, comps = 0, precision = 8;
	int h_samp[3] = { 1, 1, 1 }, v_samp[3] = { 1, 1, 1 }, comp_id[3] = { 1, 2, 3 };
	int max_h = 1, max_v = 1;
	bool has_interleaved_sos = false;
	int sos_count = 0;

	while (i < sz - 1) {
		if (buf[i] != 0xFF) { i++; continue; }
		unsigned char m = buf[i + 1];
		if (m == 0xD8 || (m >= 0xD0 && m <= 0xD7) || m == 0x01) { i += 2; continue; }
		if (m == 0xD9) break;

		size_t len = (static_cast<size_t>(buf[i + 2]) << 8) | buf[i + 3];
		if (len < 2 || i + 2 + len > sz) return nullptr;

		if (m == 0xC2) { // SOF2
			precision = buf[i + 4];
			full_h = (static_cast<int>(buf[i + 5]) << 8) | buf[i + 6];
			full_w = (static_cast<int>(buf[i + 7]) << 8) | buf[i + 8];
			comps = buf[i + 9];
			if (precision != 8 || (comps != 3 && comps != 1)) return nullptr;
			for (int c = 0; c < comps; c++) {
				comp_id[c] = buf[i + 10 + c * 3];
				h_samp[c] = buf[i + 10 + c * 3 + 1] >> 4;
				v_samp[c] = buf[i + 10 + c * 3 + 1] & 0x0F;
				if (h_samp[c] > max_h) max_h = h_samp[c];
				if (v_samp[c] > max_v) max_v = v_samp[c];
			}
		} else if (m == 0xDA) { // SOS
			sos_count++;
			int num_comps = buf[i + 4];
			if (num_comps > 1) {
				has_interleaved_sos = true;
			}
			// Skip entropy data
			size_t d_off = i + 2 + len;
			size_t next_m = d_off;
			while (next_m < sz - 1) {
				if (buf[next_m] == 0xFF && buf[next_m + 1] != 0x00 && !(buf[next_m + 1] >= 0xD0 && buf[next_m + 1] <= 0xD7)) {
					break;
				}
				next_m++;
			}
			i = next_m;
			continue;
		}
		i += 2 + len;
	}

	if (full_w <= 0 || full_h <= 0 || sos_count == 0) return nullptr;

	width = full_w;
	height = full_h;

	// Determine subsampling
	if (comps == 1) {
		subsampling = 3; // GRAY
	} else {
		if (h_samp[1] == max_h && v_samp[1] == max_v) subsampling = 0;             // 444
		else if (h_samp[1] * 2 == max_h && v_samp[1] * 2 == max_v) subsampling = 2; // 420
		else if (h_samp[1] * 2 == max_h && v_samp[1] == max_v) subsampling = 1;     // 422
		else if (h_samp[1] == max_h && v_samp[1] * 2 == max_v) subsampling = 4;     // 440
		else subsampling = 0;
	}

	int pitch = (width * 3 + 3) & ~3;
	unsigned char* out = new (std::nothrow) unsigned char[static_cast<size_t>(pitch) * height];
	if (out == nullptr) return nullptr;

	// Fast multi-stream path for non-interleaved 3-component scans
	if (comps == 3 && !has_interleaved_sos) {
		int w0 = 0, h0 = 0, w1 = 0, h1 = 0, w2 = 0, h2 = 0;
		std::vector<unsigned char> s0 = buildCompProgressiveStream(buf, sz, comp_id[0], w0, h0);
		std::vector<unsigned char> s1 = buildCompProgressiveStream(buf, sz, comp_id[1], w1, h1);
		std::vector<unsigned char> s2 = buildCompProgressiveStream(buf, sz, comp_id[2], w2, h2);

		if (w0 > 0 && h0 > 0 && w1 > 0 && h1 > 0 && w2 > 0 && h2 > 0) {
			std::vector<unsigned char> p0(static_cast<size_t>(w0) * h0);
			std::vector<unsigned char> p1(static_cast<size_t>(w1) * h1);
			std::vector<unsigned char> p2(static_cast<size_t>(w2) * h2);

			std::atomic<bool> ok(true);
			std::thread th0([&]() { if (!decodePlane(s0.data(), s0.size(), w0, h0, p0.data())) ok = false; });
			std::thread th1([&]() { if (!decodePlane(s1.data(), s1.size(), w1, h1, p1.data())) ok = false; });
			std::thread th2([&]() { if (!decodePlane(s2.data(), s2.size(), w2, h2, p2.data())) ok = false; });

			th0.join();
			th1.join();
			th2.join();

			if (ok.load()) {
				int nthreads = (int)ProcessorCount::Available();
				if (nthreads < 4) nthreads = 4;
				if (nthreads > 16) nthreads = 16;
				std::vector<std::thread> conv_threads;
				int rows_per_th = (height + nthreads - 1) / nthreads;

				for (int t = 0; t < nthreads; t++) {
					int y0 = t * rows_per_th;
					int y1 = min(height, y0 + rows_per_th);
					conv_threads.emplace_back([&, y0, y1]() {
						if (subsampling == 0) { // 4:4:4
							for (int y = y0; y < y1; y++) {
								const unsigned char* pY = p0.data() + static_cast<size_t>(y) * w0;
								const unsigned char* pCb = p1.data() + static_cast<size_t>(y) * w1;
								const unsigned char* pCr = p2.data() + static_cast<size_t>(y) * w2;
								unsigned char* pDst = out + static_cast<size_t>(y) * pitch;
								for (int x = 0; x < width; x++) {
									int y_val = pY[x];
									int cb_val = pCb[x] - 128;
									int cr_val = pCr[x] - 128;

									int r = y_val + ((91881 * cr_val + 32768) >> 16);
									int g = y_val - ((22554 * cb_val + 46802 * cr_val + 32768) >> 16);
									int b = y_val + ((116130 * cb_val + 32768) >> 16);

									pDst[x * 3 + 0] = static_cast<unsigned char>(max(0, min(255, b)));
									pDst[x * 3 + 1] = static_cast<unsigned char>(max(0, min(255, g)));
									pDst[x * 3 + 2] = static_cast<unsigned char>(max(0, min(255, r)));
								}
							}
						} else if (subsampling == 2) { // 4:2:0
							for (int y = y0; y < y1; y++) {
								size_t y_c = static_cast<size_t>(y >> 1);
								const unsigned char* pY = p0.data() + static_cast<size_t>(y) * w0;
								const unsigned char* pCb = p1.data() + y_c * w1;
								const unsigned char* pCr = p2.data() + y_c * w2;
								unsigned char* pDst = out + static_cast<size_t>(y) * pitch;
								for (int x = 0; x < width; x++) {
									int x_c = x >> 1;
									int y_val = pY[x];
									int cb_val = pCb[x_c] - 128;
									int cr_val = pCr[x_c] - 128;

									int r = y_val + ((91881 * cr_val + 32768) >> 16);
									int g = y_val - ((22554 * cb_val + 46802 * cr_val + 32768) >> 16);
									int b = y_val + ((116130 * cb_val + 32768) >> 16);

									pDst[x * 3 + 0] = static_cast<unsigned char>(max(0, min(255, b)));
									pDst[x * 3 + 1] = static_cast<unsigned char>(max(0, min(255, g)));
									pDst[x * 3 + 2] = static_cast<unsigned char>(max(0, min(255, r)));
								}
							}
						} else if (subsampling == 1) { // 4:2:2
							for (int y = y0; y < y1; y++) {
								const unsigned char* pY = p0.data() + static_cast<size_t>(y) * w0;
								const unsigned char* pCb = p1.data() + static_cast<size_t>(y) * w1;
								const unsigned char* pCr = p2.data() + static_cast<size_t>(y) * w2;
								unsigned char* pDst = out + static_cast<size_t>(y) * pitch;
								for (int x = 0; x < width; x++) {
									int x_c = x >> 1;
									int y_val = pY[x];
									int cb_val = pCb[x_c] - 128;
									int cr_val = pCr[x_c] - 128;

									int r = y_val + ((91881 * cr_val + 32768) >> 16);
									int g = y_val - ((22554 * cb_val + 46802 * cr_val + 32768) >> 16);
									int b = y_val + ((116130 * cb_val + 32768) >> 16);

									pDst[x * 3 + 0] = static_cast<unsigned char>(max(0, min(255, b)));
									pDst[x * 3 + 1] = static_cast<unsigned char>(max(0, min(255, g)));
									pDst[x * 3 + 2] = static_cast<unsigned char>(max(0, min(255, r)));
								}
							}
						} else { // 4:4:0 or fallback
							for (int y = y0; y < y1; y++) {
								size_t y_c = static_cast<size_t>(y >> 1);
								const unsigned char* pY = p0.data() + static_cast<size_t>(y) * w0;
								const unsigned char* pCb = p1.data() + y_c * w1;
								const unsigned char* pCr = p2.data() + y_c * w2;
								unsigned char* pDst = out + static_cast<size_t>(y) * pitch;
								for (int x = 0; x < width; x++) {
									int y_val = pY[x];
									int cb_val = pCb[x] - 128;
									int cr_val = pCr[x] - 128;

									int r = y_val + ((91881 * cr_val + 32768) >> 16);
									int g = y_val - ((22554 * cb_val + 46802 * cr_val + 32768) >> 16);
									int b = y_val + ((116130 * cb_val + 32768) >> 16);

									pDst[x * 3 + 0] = static_cast<unsigned char>(max(0, min(255, b)));
									pDst[x * 3 + 1] = static_cast<unsigned char>(max(0, min(255, g)));
									pDst[x * 3 + 2] = static_cast<unsigned char>(max(0, min(255, r)));
								}
							}
						}
					});
				}
				for (auto& th : conv_threads) th.join();

				if (progress != nullptr) {
					progress(user, out, width, height);
				}
				return out;
			}
		}
	}

	// Fallback single-instance decode for grayscale or interleaved scans
	jpeg_decompress_struct cinfo;
	ErrMgr err;
	cinfo.err = jpeg_std_error(&err.pub);
	err.pub.error_exit = error_exit;
	err.pub.emit_message = output_message;
	if (setjmp(err.jmp)) {
		jpeg_destroy_decompress(&cinfo);
		delete[] out;
		return nullptr;
	}

	jpeg_create_decompress(&cinfo);
	jpeg_mem_src(&cinfo, buf, sz);
	if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
		jpeg_destroy_decompress(&cinfo);
		delete[] out;
		return nullptr;
	}

	cinfo.out_color_space = JCS_EXT_BGR;
	cinfo.dct_method = JDCT_IFAST;
	cinfo.do_fancy_upsampling = FALSE;
	cinfo.dither_mode = JDITHER_NONE;
	jpeg_start_decompress(&cinfo);

	const int CHUNK = 128;
	JSAMPROW row_ptrs[CHUNK];
	while (cinfo.output_scanline < cinfo.output_height) {
		int start = cinfo.output_scanline;
		int lines = min(CHUNK, static_cast<int>(cinfo.output_height - cinfo.output_scanline));
		for (int r = 0; r < lines; r++) {
			row_ptrs[r] = out + static_cast<size_t>(start + r) * pitch;
		}
		jpeg_read_scanlines(&cinfo, row_ptrs, lines);
	}
	jpeg_finish_decompress(&cinfo);
	jpeg_destroy_decompress(&cinfo);

	if (progress != nullptr) {
		progress(user, out, width, height);
	}
	return out;
}

// Public API
bool IsParallelDecodable(const void* buffer, int sizebytes, int& width, int& height) {
	const unsigned char* buf = static_cast<const unsigned char*>(buffer);
	if (sizebytes < 64 || buf == nullptr) return false;
	if (buf[0] != 0xFF || buf[1] != 0xD8) return false;
	long sosEnd = 0, eoiPos = 0, restartInt = 0;
	bool progressive = false;
	int precision = 0, w = 0, h = 0, comps = 0, mcuW = 0, mcuH = 0;
	if (!findSegments(buf, sizebytes, &sosEnd, &eoiPos, &w, &h, &comps, &mcuW, &mcuH, &precision, &progressive, &restartInt)) {
		return false;
	}
	if (precision != 8 || restartInt != 0 || (comps != 3 && comps != 1)) {
		return false;
	}
	width = w;
	height = h;
	return true;
}

unsigned char* Decode(const void* buffer, int sizebytes, int& width, int& height, int& subsampling,
	ProgressFn progress, void* user) {
	width = height = 0;
	subsampling = -1;
	const unsigned char* buf = static_cast<const unsigned char*>(buffer);
	long sz = sizebytes;
	if (buf == nullptr || sz < 64 || buf[0] != 0xFF || buf[1] != 0xD8) return nullptr;

	long sosEnd = 0, eoiPos = 0, restartInt = 0;
	bool progressive = false;
	int precision = 0, w = 0, h = 0, comps = 0, mcuW = 0, mcuH = 0;
	if (findSegments(buf, sz, &sosEnd, &eoiPos, &w, &h, &comps, &mcuW, &mcuH, &precision, &progressive, &restartInt)) {
		if (progressive && precision == 8) {
			return DecodeProgressive(buf, static_cast<size_t>(sz), width, height, subsampling, progress, user);
		}
	}

#ifdef JPEGVIEW_DECODE_PROFILE
	const auto phaseStart = std::chrono::steady_clock::now();
#endif
	ScanInfo si;
	PrescanCtx ctx;
	if (!prescanSetup(buf, sz, si, ctx)) return nullptr;
	subsampling = si.subsampling;

	unsigned hw = ProcessorCount::Available();

	bool walked = false;
	if (sz >= 2 * 1024 * 1024 && hw >= 4 && si.mcuRows >= 8) {
		WalkerConf cfg;
		ExtractWalkerConf(ctx, si, cfg);
		int nSlices = static_cast<int>(min(12u, hw));
		walked = SpeculativeWalk(cfg, si, nSlices);
		if (walked) jpeg_destroy_decompress(&ctx.cinfo);
	}
	if (!walked) {
		prescanRun(ctx, si);
	}

#ifdef JPEGVIEW_DECODE_PROFILE
	const auto walkEnd = std::chrono::steady_clock::now();
#endif
	// Use all available CPUs for rendering; the coordinator only waits.
	int nBands = static_cast<int>((hw >= 4) ? min(12u, hw) : 4);
	if (nBands < 2) nBands = 2;
	if (nBands > si.mcuRows) nBands = si.mcuRows;

	std::vector<std::pair<int, int>> bands;
	{
		std::vector<int> availRows;
		for (int r = 1; r < si.mcuRows; r++) {
			if (si.rowStates[r].next_input_byte != nullptr) availRows.push_back(r);
		}
		if (static_cast<int>(availRows.size()) >= nBands - 1) {
			int need = nBands - 1;
			int prev = 0;
			for (int j = 1; j <= need; j++) {
				int ideal = static_cast<int>(static_cast<int64_t>(si.mcuRows) * j / nBands);
				int best = -1;
				auto it = std::lower_bound(availRows.begin(), availRows.end(), ideal);
				if (it != availRows.end()) best = *it;
				if (best <= prev && it != availRows.begin()) { --it; best = *it; }
				if (best <= prev) break;
				bands.push_back({ prev, best });
				prev = best;
			}
			bands.push_back({ prev, si.mcuRows });
		} else {
			int rowsPerBand = si.mcuRows / nBands;
			int rem = si.mcuRows % nBands;
			int cur = 0;
			for (int i = 0; i < nBands; i++) {
				int cnt = rowsPerBand + (i < rem ? 1 : 0);
				if (cnt > 0) { bands.push_back({ cur, cur + cnt }); cur += cnt; }
			}
			if (bands.empty() || bands.back().second < si.mcuRows) {
				bands.back().second = si.mcuRows;
			}
		}
	}

	int pitch = (width = si.width) * 3;
	pitch = (pitch + 3) & ~3; // 4-byte DIB alignment
	height = si.height;
	unsigned char* out = new (std::nothrow) unsigned char[static_cast<size_t>(pitch) * si.height];
	if (out == nullptr) return nullptr;

	std::atomic<bool> ok(true);
	std::atomic<int> bandsDone(0);
	std::mutex mtx;
	std::condition_variable cv;

	std::vector<std::thread> threads;
	for (size_t i = 0; i < bands.size(); i++) {
		int rowA = bands[i].first, rowB = bands[i].second;
		threads.emplace_back([&, rowA, rowB]() {
			if (!ok.load()) return;
			long bandTopPx = static_cast<long>(rowA) * si.mcuHeight;
			bool bandOk = decodeBand(buf, sz, si, rowA, rowB, out, pitch, static_cast<int>(bandTopPx));
			{
				// Publish under the same mutex as the wait predicate; otherwise
				// notification can race between its check and cv.wait().
				std::lock_guard<std::mutex> lk(mtx);
				if (!bandOk) ok = false;
				else bandsDone.fetch_add(1);
			}
			cv.notify_all();
		});
	}

	try {
		{
			std::unique_lock<std::mutex> lk(mtx);
			while (ok.load() && bandsDone.load() < static_cast<int>(bands.size())) {
				cv.wait(lk);
			}
		}
		if (ok.load() && bandsDone.load() >= static_cast<int>(bands.size()) && progress) {
			progress(user, out, width, height);
		}
		for (auto& th : threads) th.join();
	} catch (...) {
		ok = false;
	}

#ifdef JPEGVIEW_DECODE_PROFILE
	const auto bandEnd = std::chrono::steady_clock::now();
	fprintf(stderr, "JPEG phases: walk=%.2fms render=%.2fms speculative=%d bands=%zu\n",
		std::chrono::duration<double, std::milli>(walkEnd-phaseStart).count(),
		std::chrono::duration<double, std::milli>(bandEnd-walkEnd).count(), walked, bands.size());
#endif
	if (!ok) {
		delete[] out;
		return nullptr;
	}
	return out;
}

} // namespace ParallelJPEG