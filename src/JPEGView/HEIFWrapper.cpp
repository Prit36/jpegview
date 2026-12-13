#include "stdafx.h"

#include "HEIFWrapper.h"
#include "GpuHeifDecoder.h"
#include "MaxImageDef.h"
#include "ICCProfileTransform.h"
#include "ProcessorCount.h"

#include <thread>
#include <immintrin.h>
#include <algorithm>
#include <cmath>

// YCbCr (BT.x) -> RGB conversion coefficients, mirroring libheif's nclx.cc
// (get_Kr_Kb / get_YCbCr_to_RGB_coefficients) so results stay compatible
// with the library's own color conversion path.
struct YCbCrCoeffs {
	float r_cr, g_cb, g_cr, b_cb;
};

static YCbCrCoeffs GetYCbCrToRGBCoefficients(unsigned int matrix_coefficients)
{
	// Kr/Kb per matrix_coefficients, same table as libheif get_Kr_Kb()
	float Kr = 0.0f, Kb = 0.0f;
	switch (matrix_coefficients) {
		case 1:	Kr = 0.2126f; Kb = 0.0722f; break;
		case 4:	Kr = 0.30f;   Kb = 0.11f;   break;
		case 5:
		case 6:	Kr = 0.299f;  Kb = 0.114f;  break;
		case 7:	Kr = 0.212f;  Kb = 0.087f;  break;
		case 9:
		case 10: // BT.2020 (treated as NCL like libheif does)
			Kr = 0.2627f; Kb = 0.0593f; break;
		default:
			break;
	}
	if (Kr == 0.0f && Kb == 0.0f) {
		// default coefficients (Rec 601 values), same as libheif fallback
		YCbCrCoeffs c = { 1.402f, -0.344136f, -0.714136f, 1.772f };
		return c;
	}
	YCbCrCoeffs c;
	c.r_cr = 2 * (-Kr + 1);
	c.g_cb = 2 * Kb * (-Kb + 1) / (Kb + Kr - 1);
	c.g_cr = 2 * Kr * (-Kr + 1) / (Kb + Kr - 1);
	c.b_cb = 2 * (-Kb + 1);
	return c;
}

static inline unsigned char ClipU8Float(float fx)
{
	int x = (int)(fx + 0.5f);
	if (x < 0) return 0;
	if (x > 255) return 255;
	return (unsigned char)x;
}

// Bilinearly upsample one chroma row pair (2 output rows from one chroma row
// and its neighbor), matching libheif's Op_YCbCr420_bilinear_to_YCbCr444:
// chroma samples sit at the center of 2x2 luma blocks, weights are 3:1.
// out even-x uses 3:1 left:right; odd-x uses 1:3. +2 / +8 rounding as in libheif.
static inline void UpsampleRow16BilinearAVX2(const uint8_t* src, int cw, int* dst) {
	dst[0] = src[0];
	int cx = 0;
#ifdef __AVX2__
	const __m256i two = _mm256_set1_epi16(2);
	for (; cx + 16 < cw; cx += 16) {
		__m256i a = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(src + cx)));
		__m256i b = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(src + cx + 1)));
		__m256i a3 = _mm256_add_epi16(_mm256_slli_epi16(a, 1), a);
		__m256i b3 = _mm256_add_epi16(_mm256_slli_epi16(b, 1), b);
		__m256i evn = _mm256_srli_epi16(_mm256_add_epi16(_mm256_add_epi16(a3, b), two), 2);
		__m256i odd = _mm256_srli_epi16(_mm256_add_epi16(_mm256_add_epi16(a, b3), two), 2);
		__m256i pLo = _mm256_unpacklo_epi16(evn, odd);
		__m256i pHi = _mm256_unpackhi_epi16(evn, odd);
		__m256i q0 = _mm256_permute2x128_si256(pLo, pHi, 0x20);
		__m256i q1 = _mm256_permute2x128_si256(pLo, pHi, 0x31);
		int o = 2 * cx + 1;
		_mm256_storeu_si256((__m256i*)(dst + o + 0), _mm256_cvtepu16_epi32(_mm256_castsi256_si128(q0)));
		_mm256_storeu_si256((__m256i*)(dst + o + 8), _mm256_cvtepu16_epi32(_mm256_extracti128_si256(q0, 1)));
		_mm256_storeu_si256((__m256i*)(dst + o + 16), _mm256_cvtepu16_epi32(_mm256_castsi256_si128(q1)));
		_mm256_storeu_si256((__m256i*)(dst + o + 24), _mm256_cvtepu16_epi32(_mm256_extracti128_si256(q1, 1)));
	}
#endif
	for (; cx < cw - 1; cx++) {
		int o = 2 * cx + 1;
		dst[o] = (3 * src[cx] + src[cx + 1] + 2) >> 2;
		dst[o + 1] = (src[cx] + 3 * src[cx + 1] + 2) >> 2;
	}
}

static void UpsampleChromaRowPairBilinear(const uint8_t* cbTop, const uint8_t* cbBot,
	const uint8_t* crTop, const uint8_t* crBot,
	int cw, int* cbOut0, int* cbOut1, int* crOut0, int* crOut1)
{
	UpsampleRow16BilinearAVX2(cbTop, cw, cbOut0);
	UpsampleRow16BilinearAVX2(cbBot, cw, cbOut1);
	UpsampleRow16BilinearAVX2(crTop, cw, crOut0);
	UpsampleRow16BilinearAVX2(crBot, cw, crOut1);
	cbOut0[0] = (3 * cbTop[0] + cbBot[0] + 2) >> 2;
	cbOut1[0] = (cbTop[0] + 3 * cbBot[0] + 2) >> 2;
	crOut0[0] = (3 * crTop[0] + crBot[0] + 2) >> 2;
	crOut1[0] = (crTop[0] + 3 * crBot[0] + 2) >> 2;
	if (cw >= 1) {
		int o = 2 * (cw - 1);
		cbOut0[o] = cbTop[cw - 1];
		cbOut1[o] = cbBot[cw - 1];
		crOut0[o] = crTop[cw - 1];
		crOut1[o] = crBot[cw - 1];
		if (o + 1 < 2 * cw) {
			cbOut0[o + 1] = cbTop[cw - 1];
			cbOut1[o + 1] = cbBot[cw - 1];
			crOut0[o + 1] = crTop[cw - 1];
			crOut1[o + 1] = crBot[cw - 1];
		}
	}
}

// Convert planar YCbCr 4:2:0 8-bit to packed BGRA in one fused pass, matching
// libheif's pipeline result: bilinear chroma upsampling to 4:4:4 (weights 3:1,
// chroma centered on the 2x2 luma block) followed by Op_YCbCr_to_RGB with the
// nclx-derived coefficients and range handling.
// Parallelized with OpenMP over row pairs.
static void ConvertYCbCr420ToBGRA(const uint8_t* pY, int yStride,
	const uint8_t* pCb, int cbStride,
	const uint8_t* pCr, int crStride,
	int chromaRows,
	uint8_t* pDst,
	int width, int height,
	bool hasAlpha, const uint8_t* pAlphaPlane, int alphaStride,
	const YCbCrCoeffs& coeffs, bool fullRange, int bitDepth = 8, unsigned int matrixCoeffs = 2)
{
	// For 8-bit full-range YCbCr420 + Alpha, match libheif's Op_YCbCr420_to_RGB32
	// fixed-point nearest-neighbor conversion bit-for-bit.
	if (hasAlpha && fullRange && bitDepth == 8 && pAlphaPlane != NULL &&
		matrixCoeffs != 0 && matrixCoeffs != 8 && matrixCoeffs != 11 && matrixCoeffs != 14) {
		const int r_cr_i = (int)std::llround(256.0 * (double)coeffs.r_cr);
		const int g_cr_i = (int)std::llround(256.0 * (double)coeffs.g_cr);
		const int g_cb_i = (int)std::llround(256.0 * (double)coeffs.g_cb);
		const int b_cb_i = (int)std::llround(256.0 * (double)coeffs.b_cb);
		const int cw = (width + 1) / 2;
		const int workers = (int)ProcessorCount::Available();
		#pragma omp parallel num_threads(workers)
		{
			const __m256i v128 = _mm256_set1_epi32(128);
			const __m256i vrcr = _mm256_set1_epi32(r_cr_i);
			const __m256i vgcr = _mm256_set1_epi32(g_cr_i);
			const __m256i vgcb = _mm256_set1_epi32(g_cb_i);
			const __m256i vbcb = _mm256_set1_epi32(b_cb_i);
			const __m256i zero = _mm256_setzero_si256(), maxByte = _mm256_set1_epi32(255);
			#pragma omp for schedule(static)
			for (int row = 0; row < height; row++) {
				const uint8_t* lineY = pY + (size_t)row * yStride;
				const int cy = min(row >> 1, chromaRows - 1);
				const uint8_t* lineCb = pCb + (size_t)cy * cbStride;
				const uint8_t* lineCr = pCr + (size_t)cy * crStride;
				const uint8_t* lineA = pAlphaPlane + (size_t)row * alphaStride;
				uint8_t* out = pDst + (size_t)row * (size_t)width * 4;
				int col = 0;
#ifdef __AVX2__
				for (; col + 8 <= width && (col >> 1) + 4 <= cw; col += 8) {
					int cb4i, cr4i;
					memcpy(&cb4i, lineCb + (col >> 1), 4);
					memcpy(&cr4i, lineCr + (col >> 1), 4);
					__m128i cb4 = _mm_cvtsi32_si128(cb4i);
					__m128i cr4 = _mm_cvtsi32_si128(cr4i);
					__m256i cb = _mm256_sub_epi32(_mm256_cvtepu8_epi32(_mm_unpacklo_epi8(cb4, cb4)), v128);
					__m256i cr = _mm256_sub_epi32(_mm256_cvtepu8_epi32(_mm_unpacklo_epi8(cr4, cr4)), v128);
					__m256i yv = _mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i*)(lineY + col)));
					__m256i bOff = _mm256_srai_epi32(_mm256_add_epi32(_mm256_mullo_epi32(vbcb, cb), v128), 8);
					__m256i gOff = _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(_mm256_mullo_epi32(vgcb, cb), _mm256_mullo_epi32(vgcr, cr)), v128), 8);
					__m256i rOff = _mm256_srai_epi32(_mm256_add_epi32(_mm256_mullo_epi32(vrcr, cr), v128), 8);
					__m256i b = _mm256_min_epi32(maxByte, _mm256_max_epi32(zero, _mm256_add_epi32(yv, bOff)));
					__m256i g = _mm256_min_epi32(maxByte, _mm256_max_epi32(zero, _mm256_add_epi32(yv, gOff)));
					__m256i r = _mm256_min_epi32(maxByte, _mm256_max_epi32(zero, _mm256_add_epi32(yv, rOff)));
					__m256i a = _mm256_slli_epi32(_mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i*)(lineA + col))), 24);
					__m256i bgra = _mm256_or_si256(_mm256_or_si256(b, _mm256_slli_epi32(g, 8)),
						_mm256_or_si256(_mm256_slli_epi32(r, 16), a));
					_mm256_storeu_si256((__m256i*)(out + (size_t)col * 4), bgra);
				}
#endif
				for (; col < width; col++) {
					int yv = lineY[col];
					int cx = col >> 1;
					int cb = lineCb[cx] - 128;
					int cr = lineCr[cx] - 128;
					int b = yv + ((b_cb_i * cb + 128) >> 8);
					int g = yv + ((g_cb_i * cb + g_cr_i * cr + 128) >> 8);
					int r = yv + ((r_cr_i * cr + 128) >> 8);
					out[(size_t)col * 4 + 0] = (uint8_t)(b < 0 ? 0 : (b > 255 ? 255 : b));
					out[(size_t)col * 4 + 1] = (uint8_t)(g < 0 ? 0 : (g > 255 ? 255 : g));
					out[(size_t)col * 4 + 2] = (uint8_t)(r < 0 ? 0 : (r > 255 ? 255 : r));
					out[(size_t)col * 4 + 3] = lineA[col];
				}
			}
		}
		return;
	}

	const float r_cr = coeffs.r_cr, g_cb = coeffs.g_cb, g_cr = coeffs.g_cr, b_cb = coeffs.b_cb;
	const int cw = (width + 1) / 2;
	const float norm = (bitDepth == 8) ? 1.0f : (255.0f / (float)((1 << bitDepth) - 1));

	const int workers = (int)ProcessorCount::Available();
	#pragma omp parallel num_threads(workers)
	{
		// Allocate scratch once per worker, not four buffers per row pair.
		std::vector<int> cbUp0(2 * cw), cbUp1(2 * cw), crUp0(2 * cw), crUp1(2 * cw);
		std::vector<uint8_t> cbTop8, cbBot8, crTop8, crBot8;
		if (bitDepth > 8) {
			cbTop8.resize(cw); cbBot8.resize(cw); crTop8.resize(cw); crBot8.resize(cw);
		}
		#pragma omp for schedule(static)
		for (int row2 = 0; row2 < height; row2 += 2) {
		for (int dy = 0; dy < 2 && (row2 + dy) < height; dy++) {
			int row = row2 + dy;
			const uint8_t* lineY = pY + (size_t)row * yStride;
			const uint16_t* lineY16 = (const uint16_t*)lineY;
			const uint8_t* lineA = hasAlpha ? (pAlphaPlane + (size_t)row * alphaStride) : NULL;
			uint8_t* out = pDst + (size_t)row * (width * 4);

			const int* cbUp = dy ? (int*)cbUp1.data() : (int*)cbUp0.data();
			const int* crUp = dy ? (int*)crUp1.data() : (int*)crUp0.data();
			if (dy == 0 || (row2 + 1) < height) {
				if (dy == 0) {
					int cy = row2 >> 1;
					const uint8_t* cbTop = pCb + (size_t)cy * cbStride;
					const uint8_t* crTop = pCr + (size_t)cy * crStride;
					int cyNext = (cy + 1 < chromaRows) ? (cy + 1) : cy;
					const uint8_t* cbBot = pCb + (size_t)cyNext * cbStride;
					const uint8_t* crBot = pCr + (size_t)cyNext * crStride;

					if (bitDepth > 8) {
						const uint16_t* cbT16 = (const uint16_t*)cbTop;
						const uint16_t* cbB16 = (const uint16_t*)cbBot;
						const uint16_t* crT16 = (const uint16_t*)crTop;
						const uint16_t* crB16 = (const uint16_t*)crBot;
						int shift = bitDepth - 8;
						for (int x = 0; x < cw; x++) {
							cbTop8[x] = (uint8_t)(cbT16[x] >> shift);
							cbBot8[x] = (uint8_t)(cbB16[x] >> shift);
							crTop8[x] = (uint8_t)(crT16[x] >> shift);
							crBot8[x] = (uint8_t)(crB16[x] >> shift);
						}
						UpsampleChromaRowPairBilinear(cbTop8.data(), cbBot8.data(), crTop8.data(), crBot8.data(), cw,
							cbUp0.data(), cbUp1.data(), crUp0.data(), crUp1.data());
					} else {
						UpsampleChromaRowPairBilinear(cbTop, cbBot, crTop, crBot, cw,
							cbUp0.data(), cbUp1.data(), crUp0.data(), crUp1.data());
					}
				}
			}

			int col = 0;
#ifdef __AVX2__
			const __m256 center = _mm256_set1_ps(128.0f);
			const __m256 half = _mm256_set1_ps(0.5f);
			const __m256 vnorm = _mm256_set1_ps(norm);
			const __m256 vy16 = _mm256_set1_ps(16.0f);
			const __m256 vyLimScale = _mm256_set1_ps(1.1689f);
			const __m256 vuvLimScale = _mm256_set1_ps(1.1429f);
			const __m256 vbcb = _mm256_set1_ps(b_cb);
			const __m256 vgcb = _mm256_set1_ps(g_cb);
			const __m256 vgcr = _mm256_set1_ps(g_cr);
			const __m256 vrcr = _mm256_set1_ps(r_cr);
			const __m256i vOpaq = _mm256_set1_epi32((int)0xff000000);
			const __m256i zero = _mm256_setzero_si256(), maxByte = _mm256_set1_epi32(255);
			for (; col + 8 <= width; col += 8) {
				__m256 yv;
				if (bitDepth > 8) {
					__m256i yi = _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i*)(lineY16 + col)));
					yv = _mm256_mul_ps(_mm256_cvtepi32_ps(yi), vnorm);
				} else {
					__m256i yi = _mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i*)(lineY + col)));
					yv = _mm256_cvtepi32_ps(yi);
				}
				__m256 cb = _mm256_sub_ps(_mm256_cvtepi32_ps(_mm256_loadu_si256((const __m256i*)(cbUp + col))), center);
				__m256 cr = _mm256_sub_ps(_mm256_cvtepi32_ps(_mm256_loadu_si256((const __m256i*)(crUp + col))), center);
				if (!fullRange) {
					yv = _mm256_mul_ps(_mm256_sub_ps(yv, vy16), vyLimScale);
					cb = _mm256_mul_ps(cb, vuvLimScale);
					cr = _mm256_mul_ps(cr, vuvLimScale);
				}
				__m256 bf = _mm256_fmadd_ps(vbcb, cb, yv);
				__m256 gf = _mm256_fmadd_ps(vgcr, cr, _mm256_fmadd_ps(vgcb, cb, yv));
				__m256 rf = _mm256_fmadd_ps(vrcr, cr, yv);
				__m256i b = _mm256_min_epi32(maxByte, _mm256_max_epi32(zero, _mm256_cvttps_epi32(_mm256_add_ps(bf, half))));
				__m256i g = _mm256_min_epi32(maxByte, _mm256_max_epi32(zero, _mm256_cvttps_epi32(_mm256_add_ps(gf, half))));
				__m256i r = _mm256_min_epi32(maxByte, _mm256_max_epi32(zero, _mm256_cvttps_epi32(_mm256_add_ps(rf, half))));
				__m256i a = hasAlpha ? _mm256_slli_epi32(_mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i*)(lineA + col))), 24) : vOpaq;
				__m256i bgra = _mm256_or_si256(_mm256_or_si256(b, _mm256_slli_epi32(g, 8)),
					_mm256_or_si256(_mm256_slli_epi32(r, 16), a));
				_mm256_storeu_si256((__m256i*)(out + col * 4), bgra);
			}
#endif
			for (; col < width; col++) {
				float yv = (bitDepth > 8) ? ((float)lineY16[col] * norm) : (float)lineY[col];
				float cb = (float)cbUp[col] - 128.0f;
				float cr = (float)crUp[col] - 128.0f;
				if (!fullRange) {
					yv = (yv - 16.0f) * 1.1689f;
					cb = cb * 1.1429f;
					cr = cr * 1.1429f;
				}
				out[col * 4 + 0] = ClipU8Float(yv + b_cb * cb);
				out[col * 4 + 1] = ClipU8Float(yv + g_cb * cb + g_cr * cr);
				out[col * 4 + 2] = ClipU8Float(yv + r_cr * cr);
				out[col * 4 + 3] = hasAlpha ? lineA[col] : 0xFF;
			}
		}
		}
	}
}

void * HeifReader::ReadImage(int &width,
				   int &height,
				   int &nchannels,
				   int &frame_count,
				   void* &exif_chunk,
				   bool &outOfMemory,
				   bool &has_alpha,
				   int frame_index,
				   const void *buffer,
				   int sizebytes)
{
	outOfMemory = false;
	has_alpha = false;
	width = height = 0;
	nchannels = 4;

	unsigned char* pPixelData = NULL;
	exif_chunk = NULL;

	std::unique_ptr<heif_context, decltype(&heif_context_free)> context(heif_context_alloc(), heif_context_free);
	heif_error readError = heif_context_read_from_memory_without_copy(context.get(), buffer, sizebytes, NULL);
	if (readError.code != heif_error_Ok) return NULL;
	frame_count = heif_context_get_number_of_top_level_images(context.get());
	if (frame_count <= 0 || frame_index < 0 || frame_index >= frame_count) {
		return NULL;
	}
	std::vector<heif_item_id> imageIds(frame_count);
	heif_context_get_list_of_top_level_image_IDs(context.get(), imageIds.data(), frame_count);
	heif_image_handle* rawHandle = NULL;
	heif_error handleError = heif_context_get_image_handle(context.get(), imageIds[frame_index], &rawHandle);
	if (handleError.code != heif_error_Ok) return NULL;
	heif::ImageHandle handle(rawHandle);
	has_alpha = handle.has_alpha_channel();
	unsigned int hw_threads = max(1u, min(ProcessorCount::Available(), 16u));
	heif_image_tiling tiling = {};
	tiling.version = 1;
	heif_error tilingError = heif_image_handle_get_image_tiling(rawHandle, false, &tiling);
	bool parallelTiles = tilingError.code == heif_error_Ok &&
		(uint64_t)tiling.num_columns * tiling.num_rows > 1 &&
		(uint64_t)tiling.tile_width * tiling.tile_height <= 1024 * 1024;

	// Inspect the encoded layout before paying either decoder's startup cost.
	// Small-tile 8-bit 4:2:0 grids and small images are cheap in software;
	// high-bit-depth, other chroma layouts and large tiles can be much slower.
	// Those use hardware even when cold, falling back to software on failure.
	heif_colorspace sourceColorspace = heif_colorspace_undefined;
	heif_chroma sourceChroma = heif_chroma_undefined;
	heif_error formatError = heif_image_handle_get_preferred_decoding_colorspace(
		rawHandle, &sourceColorspace, &sourceChroma);
	uint64_t pixels = (uint64_t)handle.get_width() * handle.get_height();
	bool cheapSoftware = formatError.code == heif_error_Ok &&
		sourceColorspace == heif_colorspace_YCbCr && sourceChroma == heif_chroma_420 &&
		handle.get_luma_bits_per_pixel() == 8 && handle.get_chroma_bits_per_pixel() == 8 &&
		(parallelTiles || pixels <= 4 * 1024 * 1024);
	// The hardware path does not decode auxiliary alpha planes.
	if (!has_alpha && (GpuHeifDecoder::IsHardwareReady() || !cheapSoftware)) {
		if (GpuHeifDecoder::DecodeHeif(buffer, sizebytes, frame_index, width, height, nchannels,
			frame_count, (void*&)pPixelData, exif_chunk, has_alpha, outOfMemory) && pPixelData != NULL) {
			return (void*)pPixelData;
		}
		// Restore the software handle's metadata after a failed hardware attempt.
		frame_count = (int)imageIds.size();
		has_alpha = handle.has_alpha_channel();
		outOfMemory = false;
	}
	if (parallelTiles) {
		heif_context_set_max_decoding_threads(context.get(), (int)hw_threads);
	}

	struct heif_decoding_options* decode_options = heif_decoding_options_alloc();
	if (decode_options != NULL) {
		// Small grid tiles already run concurrently. Extra codec workers per tile
		// oversubscribe the CPU and repeatedly pay thread startup costs.
		decode_options->num_codec_threads = parallelTiles ? 1 : (int)max(2u, hw_threads);
		decode_options->convert_hdr_to_8bit = 1;
	}

	// Fast path: request planar YCbCr output so libheif's scalar, single-threaded
	// color conversion pipeline is bypassed entirely. The decoder's native planes
	// are converted to BGRA ourselves in one fused parallel pass below.
	heif_image* raw_image = NULL;
	heif_error decode_err = heif_decode_image(
		handle.get_raw_image_handle(),
		&raw_image,
		heif_colorspace_YCbCr,
		heif_chroma_420, // force planar 4:2:0 output
		decode_options
	);

	if (decode_err.code != heif_error_Ok || raw_image == NULL) {
		if (decode_options != NULL) {
			heif_decoding_options_free(decode_options);
		}
		return NULL;
	}

	heif::Image image(raw_image);
	bool fastPath = false;
	uint8_t* planeY = NULL; int strideY = 0;
	uint8_t* planeCb = NULL; int strideCb = 0;
	uint8_t* planeCr = NULL; int strideCr = 0;
	int bppY = image.get_bits_per_pixel(heif_channel_Y);

	if (image.get_chroma_format() == heif_chroma_420 &&
		(bppY == 8 || bppY == 10 || bppY == 12) &&
		image.get_bits_per_pixel(heif_channel_Cb) == bppY &&
		image.get_bits_per_pixel(heif_channel_Cr) == bppY) {
		planeY = image.get_plane(heif_channel_Y, &strideY);
		planeCb = image.get_plane(heif_channel_Cb, &strideCb);
		planeCr = image.get_plane(heif_channel_Cr, &strideCr);
		fastPath = (planeY != NULL && planeCb != NULL && planeCr != NULL);
	}

	if (fastPath) {
		const uint8_t* planeA = NULL;
		int strideA = 0;
		bool alphaReady = !has_alpha;
		if (has_alpha && image.has_channel(heif_channel_Alpha) && image.get_bits_per_pixel(heif_channel_Alpha) == 8 &&
			image.get_width(heif_channel_Alpha) == image.get_width(heif_channel_Y) &&
			image.get_height(heif_channel_Alpha) == image.get_height(heif_channel_Y)) {
			planeA = image.get_plane(heif_channel_Alpha, &strideA);
			alphaReady = (planeA != NULL);
		}
		if (alphaReady) {
			width = image.get_width(heif_channel_Y);
			height = image.get_height(heif_channel_Y);

			if (width > MAX_IMAGE_DIMENSION || height > MAX_IMAGE_DIMENSION ||
				abs((double)width * height) > MAX_IMAGE_PIXELS || width < 1 || height < 1) {
				if ((double)width * height > MAX_IMAGE_PIXELS) {
					outOfMemory = true;
				}
				heif_decoding_options_free(decode_options);
				return NULL;
			}

			pPixelData = new(std::nothrow) unsigned char[(size_t)width * 4 * height];
			if (pPixelData == NULL) {
				outOfMemory = true;
				heif_decoding_options_free(decode_options);
				return NULL;
			}

			YCbCrCoeffs coeffs = { 1.402f, -0.344136f, -0.714136f, 1.772f };
			bool fullRange = true;
			unsigned int matrixCoeffs = 2;
			heif_color_profile_nclx* nclx = NULL;
			heif_error nclx_err = heif_image_get_nclx_color_profile(raw_image, &nclx);
			if (nclx_err.code == heif_error_Ok && nclx != NULL) {
				matrixCoeffs = nclx->matrix_coefficients;
				coeffs = GetYCbCrToRGBCoefficients(matrixCoeffs);
				fullRange = nclx->full_range_flag != 0;
				heif_nclx_color_profile_free(nclx);
			}

			int chromaRows = image.get_height(heif_channel_Cb);
			ConvertYCbCr420ToBGRA(planeY, strideY, planeCb, strideCb, planeCr, strideCr, chromaRows, pPixelData, width, height, has_alpha, planeA, strideA, coeffs, fullRange, bppY, matrixCoeffs);

			std::vector<uint8_t> iccp = image.get_raw_color_profile();
			void* transform = ICCProfileTransform::CreateTransform(iccp.data(), (unsigned int)iccp.size(), ICCProfileTransform::FORMAT_BGRA);
			if (transform != NULL) {
				ICCProfileTransform::DoTransform(transform, pPixelData, pPixelData, width, height);
				ICCProfileTransform::DeleteTransform(transform);
			}
			fastPath = true;
		} else {
			fastPath = false;
		}
	}
	if (!fastPath) {
		// Fallback: original interleaved RGBA path (alpha images, HDR->8bit,
		// monochrome, 444, unusual subsamplings etc.)
		heif_image* rgba_image = NULL;
		heif_error rgba_err = heif_decode_image(
			handle.get_raw_image_handle(),
			&rgba_image,
			heif_colorspace_RGB,
			heif_chroma_interleaved_RGBA,
			decode_options
		);

		image = heif::Image(NULL); // release the YCbCr attempt early

		if (rgba_err.code != heif_error_Ok || rgba_image == NULL) {
			heif_decoding_options_free(decode_options);
			return NULL;
		}
		image = heif::Image(rgba_image);
		int stride;
		uint8_t* data = image.get_plane(heif_channel_interleaved, &stride);
		width = image.get_width(heif_channel_interleaved);
		height = image.get_height(heif_channel_interleaved);

		if (width > MAX_IMAGE_DIMENSION || height > MAX_IMAGE_DIMENSION) {
			heif_decoding_options_free(decode_options);
			return NULL;
		}
		if (abs((double)width * height) > MAX_IMAGE_PIXELS) {
			outOfMemory = true;
			heif_decoding_options_free(decode_options);
			return NULL;
		}
		if (width < 1 || height < 1 || width * nchannels > stride) {
			heif_decoding_options_free(decode_options);
			return NULL;
		}

		int size = width * nchannels * height;
		pPixelData = new(std::nothrow) unsigned char[size];
		if (pPixelData == NULL) {
			outOfMemory = true;
			heif_decoding_options_free(decode_options);
			return NULL;
		}
		std::vector<uint8_t> iccp = image.get_raw_color_profile();
		void* transform = ICCProfileTransform::CreateTransform(iccp.data(), (unsigned int)iccp.size(), ICCProfileTransform::FORMAT_RGBA);
		if (!ICCProfileTransform::DoTransform(transform, data, pPixelData, width, height, stride)) {
			#pragma omp parallel for
			for (int row = 0; row < height; row++) {
				const uint8_t* pSrc = data + row * stride;
				uint8_t* pDst = pPixelData + row * (width * 4);
				int col = 0;
#ifdef __AVX2__
				__m256i shuffle_mask_256 = _mm256_setr_epi8(
					2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15,
					2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15
				);
				for (; col + 7 < width; col += 8) {
					__m256i src_pixels = _mm256_loadu_si256((const __m256i*)(pSrc + col * 4));
					__m256i bgra_pixels = _mm256_shuffle_epi8(src_pixels, shuffle_mask_256);
					_mm256_storeu_si256((__m256i*)(pDst + col * 4), bgra_pixels);
				}
#elif defined(__SSSE3__)
				__m128i shuffle_mask_128 = _mm_setr_epi8(
					2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15
				);
				for (; col + 3 < width; col += 4) {
					__m128i src_pixels = _mm_loadu_si128((const __m128i*)(pSrc + col * 4));
					__m128i bgra_pixels = _mm_shuffle_epi8(src_pixels, shuffle_mask_128);
					_mm_storeu_si128((__m128i*)(pDst + col * 4), bgra_pixels);
				}
#endif
				for (; col < width; col++) {
					const uint32_t* p = (const uint32_t*)(pSrc + col * 4);
					uint32_t* o = (uint32_t*)(pDst + col * 4);
					*o = _rotr(_byteswap_ulong(*p), 8);
				}
			}
		}
		ICCProfileTransform::DeleteTransform(transform);
	}

	heif_decoding_options_free(decode_options);

	std::vector<heif_item_id> exif_blocks = handle.get_list_of_metadata_block_IDs("Exif");

	if (!exif_blocks.empty()) {
		std::vector<uint8_t> exif = handle.get_metadata(exif_blocks[0]);
		// 65538 magic number comes from investigations by qbnu
		// see https://github.com/sylikc/jpegview/pull/213#pullrequestreview-1494451359 for more details
		/*
		* These libraries all have their own ideas about where to start the Exif data from.
		* JPEG Exif blocks are in the format
		  FF E1 SS SS 45 78 69 66 00 00 [data]

		  The SS SS is a big-endian unsigned short representing the size of everything after FF E1.

		  libjxl gives 00 00 00 00 [data]
		  libheif gives 00 00 00 00 45 78 69 66 00 00 [data]
		  libavif, libwebp and libpng give [data], so they have different limits for size.

		  If you want I can change it to 65536 + an offset and add notes explaining why.
		*/
		if (exif.size() > 8 && exif.size() < 65538) {
			exif_chunk = malloc(exif.size());
			if (exif_chunk != NULL) {
				memcpy(exif_chunk, exif.data(), exif.size());
				*((unsigned short*)exif_chunk) = _byteswap_ushort(0xFFE1);
				*((unsigned short*)exif_chunk + 1) = _byteswap_ushort((unsigned short)(exif.size() - 2));
			}
		}
	}

	if (pPixelData != NULL && !has_alpha) {
		GpuHeifDecoder::StartHardwareInitialization();
	}
	return (void*)pPixelData;
}
