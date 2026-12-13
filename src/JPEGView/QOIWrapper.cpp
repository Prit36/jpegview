#include "stdafx.h"

#include "QOIWrapper.h"
#define QOI_IMPLEMENTATION
#define QOI_NO_STDIO
#include "qoi/qoi.h"
#include "MaxImageDef.h"
#include "Helpers.h"

#define LINEAR_TO_SRGB(rgb) ((rgb) > 0 ? ((rgb) < 255 ? (255.0 * (1.055 * pow((rgb)/255.0, 1.0/2.4) - 0.055)) : 255) : 0)

void* QoiReaderWriter::ReadImage(int& width,
	int& height,
	int& nchannels,
	bool& outOfMemory,
	const void* buffer,
	int sizebytes,
	bool* has_alpha)
{
	outOfMemory = false;
	if (has_alpha) *has_alpha = true;
	if (buffer == NULL || sizebytes < QOI_HEADER_SIZE + (int)sizeof(qoi_padding))
		return NULL;

	const unsigned char* bytes = (const unsigned char*)buffer;
	int p = 0;
	unsigned int header_magic = qoi_read_32(bytes, &p);
	unsigned int w = qoi_read_32(bytes, &p);
	unsigned int h = qoi_read_32(bytes, &p);
	unsigned char ch = bytes[p++];
	unsigned char cs = bytes[p++];

	if (header_magic != QOI_MAGIC || w == 0 || h == 0 || (ch != 3 && ch != 4) || cs > 1)
		return NULL;
	if ((double)w * h > MAX_IMAGE_PIXELS) {
		outOfMemory = true;
		return NULL;
	}
	if (w > MAX_IMAGE_DIMENSION || h > MAX_IMAGE_DIMENSION)
		return NULL;

	width = (int)w;
	height = (int)h;
	nchannels = ch;

	// Fast direct-to-BGRA decode for QOI_SRGB (zero intermediate allocation or extra pass)
	if (cs == QOI_SRGB) {
		int decoded_stride = width * nchannels;
		int padded_stride = Helpers::DoPadding(decoded_stride, 4);
		unsigned char* pPixelData = new(std::nothrow) unsigned char[(size_t)padded_stride * height];
		if (pPixelData == NULL) {
			outOfMemory = true;
			return NULL;
		}

		qoi_rgba_t index[64] = { 0 };
		qoi_rgba_t px;
		px.rgba.r = 0; px.rgba.g = 0; px.rgba.b = 0; px.rgba.a = 255;
		int run = 0;
		const int chunks_len = sizebytes - (int)sizeof(qoi_padding);
		uint8_t alphaAnd = 0xFF;

		if (nchannels == 4) {
			// Direct 32-bit BGRA writes (BGR packed into low 24 bits, alpha in top 8 bits)
			uint32_t bgraIndex[64] = { 0 };
			uint32_t bgra = 0xFF000000u;
			uint32_t* dst = (uint32_t*)pPixelData;
			const size_t totalPx = (size_t)width * height;
			size_t idx = 0;
			while (idx < totalPx) {
				if (run > 0) {
					size_t fill = (size_t)run;
					if (idx + fill > totalPx) fill = totalPx - idx;
					run -= (int)fill;
					for (size_t k = 0; k < fill; k++) dst[idx + k] = bgra;
					idx += fill;
					continue;
				}
				if (p < chunks_len) {
					int b1 = bytes[p++];
					if (b1 == QOI_OP_RGB) {
						px.rgba.r = bytes[p++];
						px.rgba.g = bytes[p++];
						px.rgba.b = bytes[p++];
					} else if (b1 == QOI_OP_RGBA) {
						px.rgba.r = bytes[p++];
						px.rgba.g = bytes[p++];
						px.rgba.b = bytes[p++];
						px.rgba.a = bytes[p++];
						alphaAnd &= px.rgba.a;
					} else if ((b1 & QOI_MASK_2) == QOI_OP_INDEX) {
						px = index[b1];
						alphaAnd &= px.rgba.a;
					} else if ((b1 & QOI_MASK_2) == QOI_OP_DIFF) {
						px.rgba.r += ((b1 >> 4) & 0x03) - 2;
						px.rgba.g += ((b1 >> 2) & 0x03) - 2;
						px.rgba.b += (b1 & 0x03) - 2;
					} else if ((b1 & QOI_MASK_2) == QOI_OP_LUMA) {
						int b2 = bytes[p++];
						int vg = (b1 & 0x3f) - 32;
						px.rgba.r += vg - 8 + ((b2 >> 4) & 0x0f);
						px.rgba.g += vg;
						px.rgba.b += vg - 8 + (b2 & 0x0f);
					} else if ((b1 & QOI_MASK_2) == QOI_OP_RUN) {
						run = (b1 & 0x3f);
					}
					int hidx = QOI_COLOR_HASH(px) & 63;
					index[hidx] = px;
					bgra = ((uint32_t)px.rgba.a << 24) | ((uint32_t)px.rgba.r << 16) | ((uint32_t)px.rgba.g << 8) | (uint32_t)px.rgba.b;
					bgraIndex[hidx] = bgra;
				}
				dst[idx++] = bgra;
			}
			if (has_alpha) *has_alpha = (alphaAnd != 0xFF);
		} else {
			if (has_alpha) *has_alpha = false;
			for (int y = 0; y < height; ++y) {
				unsigned char* pDstRow = pPixelData + (size_t)y * padded_stride;
				for (int x = 0; x < width; ++x) {
					if (run > 0) {
						run--;
					} else if (p < chunks_len) {
						int b1 = bytes[p++];
						if (b1 == QOI_OP_RGB) {
							px.rgba.r = bytes[p++];
							px.rgba.g = bytes[p++];
							px.rgba.b = bytes[p++];
						} else if (b1 == QOI_OP_RGBA) {
							px.rgba.r = bytes[p++];
							px.rgba.g = bytes[p++];
							px.rgba.b = bytes[p++];
							px.rgba.a = bytes[p++];
						} else if ((b1 & QOI_MASK_2) == QOI_OP_INDEX) {
							px = index[b1];
						} else if ((b1 & QOI_MASK_2) == QOI_OP_DIFF) {
							px.rgba.r += ((b1 >> 4) & 0x03) - 2;
							px.rgba.g += ((b1 >> 2) & 0x03) - 2;
							px.rgba.b += (b1 & 0x03) - 2;
						} else if ((b1 & QOI_MASK_2) == QOI_OP_LUMA) {
							int b2 = bytes[p++];
							int vg = (b1 & 0x3f) - 32;
							px.rgba.r += vg - 8 + ((b2 >> 4) & 0x0f);
							px.rgba.g += vg;
							px.rgba.b += vg - 8 + (b2 & 0x0f);
						} else if ((b1 & QOI_MASK_2) == QOI_OP_RUN) {
							run = (b1 & 0x3f);
						}
						index[QOI_COLOR_HASH(px) & 63] = px;
					}
					int dstIdx = x * 3;
					pDstRow[dstIdx] = px.rgba.b;
					pDstRow[dstIdx + 1] = px.rgba.g;
					pDstRow[dstIdx + 2] = px.rgba.r;
				}
			}
		}
		return (void*)pPixelData;
	}

	// QOI_LINEAR fallback via reference qoi_decode + sRGB conversion
	qoi_desc desc = { 0 };
	unsigned char* pDecodedPixels = (unsigned char*)qoi_decode(buffer, sizebytes, &desc, 0);
	if (pDecodedPixels == NULL)
		return NULL;
	int decoded_stride = width * nchannels;
	int padded_stride = Helpers::DoPadding(decoded_stride, 4);
	unsigned char* pPixelData = new(std::nothrow) unsigned char[(size_t)padded_stride * height];
	if (pPixelData != NULL) {
		for (int y = 0; y < height; ++y) {
			const unsigned char* pSrcRow = pDecodedPixels + (size_t)y * decoded_stride;
			unsigned char* pDstRow = pPixelData + (size_t)y * padded_stride;
			for (int x = 0; x < width; ++x) {
				int srcIdx = x * nchannels;
				int dstIdx = x * nchannels;
				pDstRow[dstIdx    ] = (unsigned char)LINEAR_TO_SRGB(pSrcRow[srcIdx + 2]);
				pDstRow[dstIdx + 1] = (unsigned char)LINEAR_TO_SRGB(pSrcRow[srcIdx + 1]);
				pDstRow[dstIdx + 2] = (unsigned char)LINEAR_TO_SRGB(pSrcRow[srcIdx    ]);
				if (nchannels == 4)
					pDstRow[dstIdx + 3] = pSrcRow[srcIdx + 3];
			}
		}
	} else {
		outOfMemory = true;
	}
	QOI_FREE(pDecodedPixels);
	return (void*)pPixelData;
}

void* QoiReaderWriter::Compress(const void* source,
	int width,
	int height,
	int& len) {

	int nchannels = 3;
	void* pOutput = NULL;

	qoi_desc desc;
	desc.width = width;
	desc.height = height;
	desc.channels = nchannels;
	desc.colorspace = QOI_SRGB;
	int input_stride = width * nchannels;
	int padded_stride = Helpers::DoPadding(input_stride, 4);
	unsigned char* pPixelData = new(std::nothrow) unsigned char[input_stride * height];
	const unsigned char* pSourcePixels = (const unsigned char*)source;
	if (pPixelData != NULL) {
		// Copy from BGR to RGB using efficient scanline indexing
		for (int y = 0; y < height; ++y) {
			const unsigned char* pSrcRow = pSourcePixels + y * padded_stride;
			unsigned char* pDstRow = pPixelData + y * input_stride;
			for (int x = 0; x < width; ++x) {
				int idx = x * nchannels;
				pDstRow[idx    ] = pSrcRow[idx + 2];
				pDstRow[idx + 1] = pSrcRow[idx + 1];
				pDstRow[idx + 2] = pSrcRow[idx    ];
			}
		}
		pOutput = qoi_encode(pPixelData, &desc, &len);
		delete[] pPixelData;
	}
	return pOutput;
}

void QoiReaderWriter::FreeMemory(void* pointer) {
	QOI_FREE(pointer);
}
