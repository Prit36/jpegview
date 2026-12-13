#include "stdafx.h"

#include "AVIFWrapper.h"
#include "avif/avif.h"
#include "BasicProcessing.h"
#include "MaxImageDef.h"
#include "ICCProfileTransform.h"
#include "SettingsProvider.h"
#include "ProcessorCount.h"
#include <immintrin.h>
#include <thread>
#include <vector>
#include <algorithm>

struct AvifReader::avif_cache {
	avifDecoder* decoder;
	avifRGBImage rgb;
	uint8_t* data;
	size_t data_size;
	void* transform;
};

AvifReader::avif_cache AvifReader::cache = { 0 };

// Multi-threaded AVX2+FMA bilinear YUV420 8-bit -> BGRA matching libavif reformat.c exactly
static bool TryConvertAVIFYUV420_8bit(const avifImage* img, uint8_t* dst) {
	if (!img || img->depth != 8 || img->yuvFormat != AVIF_PIXEL_FORMAT_YUV420) return false;
	if (!img->yuvPlanes[AVIF_CHAN_Y] || !img->yuvPlanes[AVIF_CHAN_U] || !img->yuvPlanes[AVIF_CHAN_V]) return false;
	if (img->alphaPlane && img->alphaPremultiplied) return false;

	float kr = 0.299f, kb = 0.114f;
	switch (img->matrixCoefficients) {
		case AVIF_MATRIX_COEFFICIENTS_BT709: kr = 0.2126f; kb = 0.0722f; break;
		case AVIF_MATRIX_COEFFICIENTS_FCC: kr = 0.30f; kb = 0.11f; break;
		case AVIF_MATRIX_COEFFICIENTS_BT470BG:
		case AVIF_MATRIX_COEFFICIENTS_BT601:
		case AVIF_MATRIX_COEFFICIENTS_UNSPECIFIED: kr = 0.299f; kb = 0.114f; break;
		case AVIF_MATRIX_COEFFICIENTS_SMPTE240: kr = 0.212f; kb = 0.087f; break;
		case AVIF_MATRIX_COEFFICIENTS_BT2020_NCL: kr = 0.2627f; kb = 0.0593f; break;
		default: return false;
	}
	const float kg = 1.0f - kr - kb;
	const bool fullRange = (img->yuvRange == AVIF_RANGE_FULL);
	const float yScale = (fullRange ? (1.0f / 255.0f) : (1.0f / 219.0f)) * 255.0f;
	const float yOffset = fullRange ? 0.0f : 16.0f;
	const float uvScale16 = (fullRange ? (1.0f / 255.0f) : (1.0f / 224.0f)) * (255.0f / 16.0f);
	const float uvCenter = 128.0f * 16.0f;
	const float r_cr = 2.0f * (1.0f - kr);
	const float b_cb = 2.0f * (1.0f - kb);
	const float g_cr = -2.0f * (kr * (1.0f - kr)) / kg;
	const float g_cb = -2.0f * (kb * (1.0f - kb)) / kg;

	const int w = (int)img->width, h = (int)img->height;
	const int cw = (w + 1) / 2;
	const uint8_t* yPlane = img->yuvPlanes[AVIF_CHAN_Y];
	const uint8_t* uPlane = img->yuvPlanes[AVIF_CHAN_U];
	const uint8_t* vPlane = img->yuvPlanes[AVIF_CHAN_V];
	const uint8_t* aPlane = img->alphaPlane;
	const int yStride = (int)img->yuvRowBytes[AVIF_CHAN_Y];
	const int uStride = (int)img->yuvRowBytes[AVIF_CHAN_U];
	const int vStride = (int)img->yuvRowBytes[AVIF_CHAN_V];
	const int aStride = (int)img->alphaRowBytes;
	const int outStride = w * 4;

	const int threads = (w * h >= 262144) ? (int)min(12u, max(1u, ProcessorCount::Available())) : 1;
	auto worker = [&](int j0, int j1) {
		std::vector<int16_t> uVert(cw + 16), vVert(cw + 16);
		std::vector<int32_t> uUp(w + 16), vUp(w + 16);
		const __m256 vyScale = _mm256_set1_ps(yScale);
		const __m256 vyOff = _mm256_set1_ps(yOffset);
		const __m256 vuvScale = _mm256_set1_ps(uvScale16);
		const __m256 vuvCenter = _mm256_set1_ps(uvCenter);
		const __m256 vrcr = _mm256_set1_ps(r_cr);
		const __m256 vbcb = _mm256_set1_ps(b_cb);
		const __m256 vgcr = _mm256_set1_ps(g_cr);
		const __m256 vgcb = _mm256_set1_ps(g_cb);
		const __m256 vhalf = _mm256_set1_ps(0.5f);
		const __m256i vzero = _mm256_setzero_si256();
		const __m256i vmax = _mm256_set1_epi32(255);
		const __m256i vopaq = _mm256_set1_epi32((int)0xFF000000);
		const __m128i three16 = _mm_set1_epi16(3);

		for (int j = j0; j < j1; j++) {
			const int uvJ = j >> 1;
			const int uvAdj = (j == 0 || (j == h - 1 && (j & 1))) ? 0 : ((j & 1) ? 1 : -1);
			const uint8_t* uA = uPlane + (size_t)uvJ * uStride;
			const uint8_t* uB = uPlane + (size_t)(uvJ + uvAdj) * uStride;
			const uint8_t* vA = vPlane + (size_t)uvJ * vStride;
			const uint8_t* vB = vPlane + (size_t)(uvJ + uvAdj) * vStride;

			// Vertical 3:1 blend: 3 * rowA + rowB
			int cx = 0;
			for (; cx + 16 <= cw; cx += 16) {
				__m256i ua = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(uA + cx)));
				__m256i ub = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(uB + cx)));
				__m256i us = _mm256_add_epi16(_mm256_sub_epi16(_mm256_slli_epi16(ua, 2), ua), ub);
				_mm256_storeu_si256((__m256i*)(uVert.data() + cx), us);

				__m256i va = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(vA + cx)));
				__m256i vb = _mm256_cvtepu8_epi16(_mm_loadu_si128((const __m128i*)(vB + cx)));
				__m256i vs = _mm256_add_epi16(_mm256_sub_epi16(_mm256_slli_epi16(va, 2), va), vb);
				_mm256_storeu_si256((__m256i*)(vVert.data() + cx), vs);
			}
			for (; cx < cw; cx++) {
				uVert[cx] = (int16_t)(3 * uA[cx] + uB[cx]);
				vVert[cx] = (int16_t)(3 * vA[cx] + vB[cx]);
			}

			// Horizontal 3:1 upsample (left sample weight 3, right sample weight 1)
			uUp[0] = 4 * uVert[0];
			vUp[0] = 4 * vVert[0];
			int hx = 0;
			for (; hx + 8 < cw - 1; hx += 8) {
				__m128i u0 = _mm_loadu_si128((const __m128i*)(uVert.data() + hx));
				__m128i u1 = _mm_loadu_si128((const __m128i*)(uVert.data() + hx + 1));
				__m128i uOdd = _mm_add_epi16(_mm_mullo_epi16(u0, three16), u1);
				__m128i uEvn = _mm_add_epi16(_mm_mullo_epi16(u1, three16), u0);
				__m256i uPairLo = _mm256_cvtepu16_epi32(_mm_unpacklo_epi16(uOdd, uEvn));
				__m256i uPairHi = _mm256_cvtepu16_epi32(_mm_unpackhi_epi16(uOdd, uEvn));
				_mm256_storeu_si256((__m256i*)(uUp.data() + 1 + 2 * hx), uPairLo);
				_mm256_storeu_si256((__m256i*)(uUp.data() + 9 + 2 * hx), uPairHi);

				__m128i v0 = _mm_loadu_si128((const __m128i*)(vVert.data() + hx));
				__m128i v1 = _mm_loadu_si128((const __m128i*)(vVert.data() + hx + 1));
				__m128i vOdd = _mm_add_epi16(_mm_mullo_epi16(v0, three16), v1);
				__m128i vEvn = _mm_add_epi16(_mm_mullo_epi16(v1, three16), v0);
				__m256i vPairLo = _mm256_cvtepu16_epi32(_mm_unpacklo_epi16(vOdd, vEvn));
				__m256i vPairHi = _mm256_cvtepu16_epi32(_mm_unpackhi_epi16(vOdd, vEvn));
				_mm256_storeu_si256((__m256i*)(vUp.data() + 1 + 2 * hx), vPairLo);
				_mm256_storeu_si256((__m256i*)(vUp.data() + 9 + 2 * hx), vPairHi);
			}
			for (; hx < cw - 1; hx++) {
				int o = 1 + 2 * hx;
				uUp[o] = 3 * uVert[hx] + uVert[hx + 1];
				uUp[o + 1] = 3 * uVert[hx + 1] + uVert[hx];
				vUp[o] = 3 * vVert[hx] + vVert[hx + 1];
				vUp[o + 1] = 3 * vVert[hx + 1] + vVert[hx];
			}
			if ((w & 1) == 0 && w >= 2) {
				uUp[w - 1] = 4 * uVert[cw - 1];
				vUp[w - 1] = 4 * vVert[cw - 1];
			}

			const uint8_t* lineY = yPlane + (size_t)j * yStride;
			const uint8_t* lineA = aPlane ? (aPlane + (size_t)j * aStride) : nullptr;
			uint8_t* out = dst + (size_t)j * outStride;
			int i = 0;
			for (; i + 8 <= w; i += 8) {
				__m256 yv = _mm256_mul_ps(_mm256_sub_ps(_mm256_cvtepi32_ps(_mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i*)(lineY + i)))), vyOff), vyScale);
				__m256 cb = _mm256_mul_ps(_mm256_sub_ps(_mm256_cvtepi32_ps(_mm256_loadu_si256((const __m256i*)(uUp.data() + i))), vuvCenter), vuvScale);
				__m256 cr = _mm256_mul_ps(_mm256_sub_ps(_mm256_cvtepi32_ps(_mm256_loadu_si256((const __m256i*)(vUp.data() + i))), vuvCenter), vuvScale);

				__m256 rf = _mm256_fmadd_ps(vrcr, cr, yv);
				__m256 gf = _mm256_fmadd_ps(vgcr, cr, _mm256_fmadd_ps(vgcb, cb, yv));
				__m256 bf = _mm256_fmadd_ps(vbcb, cb, yv);

				__m256i b = _mm256_min_epi32(vmax, _mm256_max_epi32(vzero, _mm256_cvttps_epi32(_mm256_add_ps(bf, vhalf))));
				__m256i g = _mm256_min_epi32(vmax, _mm256_max_epi32(vzero, _mm256_cvttps_epi32(_mm256_add_ps(gf, vhalf))));
				__m256i r = _mm256_min_epi32(vmax, _mm256_max_epi32(vzero, _mm256_cvttps_epi32(_mm256_add_ps(rf, vhalf))));
				__m256i a = lineA ? _mm256_slli_epi32(_mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i*)(lineA + i))), 24) : vopaq;
				__m256i bgra = _mm256_or_si256(_mm256_or_si256(b, _mm256_slli_epi32(g, 8)), _mm256_or_si256(_mm256_slli_epi32(r, 16), a));
				_mm256_storeu_si256((__m256i*)(out + i * 4), bgra);
			}
			for (; i < w; i++) {
				float yv = ((float)lineY[i] - yOffset) * yScale;
				float cb = ((float)uUp[i] - uvCenter) * uvScale16;
				float cr = ((float)vUp[i] - uvCenter) * uvScale16;
				int b = (int)(yv + b_cb * cb + 0.5f);
				int g = (int)(yv + g_cb * cb + g_cr * cr + 0.5f);
				int r = (int)(yv + r_cr * cr + 0.5f);
				out[i * 4 + 0] = (uint8_t)max(0, min(255, b));
				out[i * 4 + 1] = (uint8_t)max(0, min(255, g));
				out[i * 4 + 2] = (uint8_t)max(0, min(255, r));
				out[i * 4 + 3] = lineA ? lineA[i] : 255;
			}
		}
	};

	if (threads <= 1) {
		worker(0, h);
	} else {
		std::vector<std::thread> pool;
		for (int t = 0; t < threads; t++) {
			int j0 = h * t / threads;
			int j1 = h * (t + 1) / threads;
			if (j0 < j1) pool.emplace_back(worker, j0, j1);
		}
		for (auto& th : pool) th.join();
	}
	return true;
}

void* AvifReader::ReadImage(int& width,
	int& height,
	int& nchannels,
	bool& has_animation,
	int frame_index,
	int& frame_count,
	int& frame_time,
	void*& exif_chunk,
	bool& outOfMemory,
	const void* buffer,
	int sizebytes,
	bool* has_alpha)
{
	outOfMemory = false;
	width = height = 0;
	nchannels = 4;
	has_animation = false;
	exif_chunk = NULL;
	if (has_alpha) *has_alpha = true;

	avifResult result;
	int nthreads = (int)min(16u, max(1u, ProcessorCount::Available()));
	if (nthreads < 4) nthreads = 256;

	// Parse from borrowed buffer first to avoid copying still images
	if (cache.decoder == NULL) {
		avifDecoder* dec = avifDecoderCreate();
		if (dec == NULL) return NULL;
		dec->maxThreads = nthreads;
		dec->strictFlags = AVIF_STRICT_DISABLED;
		result = avifDecoderSetIOMemory(dec, (const uint8_t*)buffer, sizebytes);
		if (result != AVIF_RESULT_OK || avifDecoderParse(dec) != AVIF_RESULT_OK) {
			avifDecoderDestroy(dec);
			return NULL;
		}
		if (dec->imageCount > 1) {
			cache.data = (uint8_t*)malloc(sizebytes);
			if (cache.data == NULL) {
				avifDecoderDestroy(dec);
				outOfMemory = true;
				return NULL;
			}
			memcpy(cache.data, buffer, sizebytes);
			cache.data_size = sizebytes;
			avifDecoderSetIOMemory(dec, cache.data, sizebytes);
			if (avifDecoderParse(dec) != AVIF_RESULT_OK) {
				avifDecoderDestroy(dec);
				free(cache.data);
				cache = { 0 };
				return NULL;
			}
		}
		cache.decoder = dec;
		cache.rgb = { 0 };
	}

	// Decode a frame
	result = avifDecoderNthImage(cache.decoder, frame_index);
	if (result != AVIF_RESULT_OK) {
		DeleteCache();
		return NULL;
	}
	avifRGBImageSetDefaults(&cache.rgb, cache.decoder->image);
	cache.rgb.depth = 8;
	cache.rgb.format = AVIF_RGB_FORMAT_BGRA;
	cache.rgb.maxThreads = nthreads;

	width = cache.rgb.width;
	height = cache.rgb.height;
	has_animation = cache.decoder->imageCount > 1;
	frame_count = cache.decoder->imageCount;
	frame_time = (int)(cache.decoder->imageTiming.duration * 1000.0);
	if (has_alpha) *has_alpha = (cache.decoder->image->alphaPlane != NULL);

	size_t size = (size_t)width * nchannels * height;
	cache.rgb.pixels = new(std::nothrow) unsigned char[size];
	if (cache.rgb.pixels == NULL) {
		outOfMemory = true;
		DeleteCache();
		return NULL;
	}
	cache.rgb.rowBytes = width * nchannels;
	if (!TryConvertAVIFYUV420_8bit(cache.decoder->image, cache.rgb.pixels)) {
		result = avifImageYUVToRGB(cache.decoder->image, &cache.rgb);
		if (result != AVIF_RESULT_OK) {
			delete[] cache.rgb.pixels;
			DeleteCache();
			return NULL;
		}
	}

	// Handle clap, irot and imir boxes
	avifTransformFlags flags = cache.decoder->image->transformFlags;
	if (flags & AVIF_TRANSFORM_CLAP) {
		avifCleanApertureBox* clap = &cache.decoder->image->clap;
		avifCropRect crop;
		avifDiagnostics diag;
		if (avifCropRectFromCleanApertureBox(&crop, clap, width, height, &diag)) {
			POINT point = { crop.x, crop.y };
			SIZE sz = { crop.width, crop.height };
			void* pixels = CBasicProcessing::Crop32bpp(width, height, cache.rgb.pixels, CRect(point, sz));
			if (pixels != NULL) {
				delete[] cache.rgb.pixels;
				cache.rgb.pixels = (uint8_t*)pixels;
				width = crop.width;
				height = crop.height;
			}
		}
	}
	if (flags & AVIF_TRANSFORM_IROT) {
		int angle = 360 - cache.decoder->image->irot.angle * 90;
		void* pixels = CBasicProcessing::Rotate32bpp(width, height, cache.rgb.pixels, angle);
		if (pixels != NULL) {
			delete[] cache.rgb.pixels;
			cache.rgb.pixels = (uint8_t*)pixels;
			if (angle != 180) {
				int temp = width;
				width = height;
				height = temp;
			}
		}
	}
	if (flags & AVIF_TRANSFORM_IMIR) {
		void* pixels = CBasicProcessing::Mirror32bpp(width, height, cache.rgb.pixels, cache.decoder->image->imir.axis);
		if (pixels != NULL) {
			delete[] cache.rgb.pixels;
			cache.rgb.pixels = (uint8_t*)pixels;
		}
	}

	if (CSettingsProvider::This().UseEmbeddedColorProfiles()) {
		avifRWData icc = cache.decoder->image->icc;
		if (cache.transform == NULL)
			cache.transform = ICCProfileTransform::CreateTransform(icc.data, (unsigned int)icc.size, ICCProfileTransform::FORMAT_BGRA);
		ICCProfileTransform::DoTransform(cache.transform, cache.rgb.pixels, cache.rgb.pixels, width, height);
	}

	avifRWData exif = cache.decoder->image->exif;
	if (exif.size > 8 && exif.size < 65528 && exif.data != NULL) {
		exif_chunk = malloc(exif.size + 10);
		if (exif_chunk != NULL) {
			memcpy(exif_chunk, "\xFF\xE1\0\0Exif\0\0", 10);
			*((unsigned short*)exif_chunk + 1) = _byteswap_ushort((unsigned short)(exif.size + 8));
			memcpy((uint8_t*)exif_chunk + 10, exif.data, exif.size);
		}
	}

	void* pPixelData = cache.rgb.pixels;
	if (!has_animation)
		DeleteCache();

	return pPixelData;
}

void AvifReader::DeleteCache() {
	if (cache.decoder)
		avifDecoderDestroy(cache.decoder);
	free(cache.data);
	ICCProfileTransform::DeleteTransform(cache.transform);
	cache = { 0 };
}
