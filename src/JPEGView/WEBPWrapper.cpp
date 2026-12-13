#include "stdafx.h"

#include "WEBPWrapper.h"
#include "webp/decode.h"
#include "webp/encode.h"
#include "webp/demux.h"
#include "MaxImageDef.h"
#include "Helpers.h"
#include "ICCProfileTransform.h"
#include "SettingsProvider.h"

struct WebpReaderWriter::webp_cache {
	WebPAnimDecoder* decoder;
	WebPData data;
	int prev_frame_timestamp;
	int width;
	int height;
	void* transform;
	bool has_alpha;
};

WebpReaderWriter::webp_cache WebpReaderWriter::cache = { 0 };

// Zero-allocation RIFF chunk scanner for WEBP EXIF and ICCP metadata
static void ScanWebpMetadataChunks(const uint8_t* data, size_t size,
	const uint8_t*& outIcc, size_t& outIccSize,
	const uint8_t*& outExif, size_t& outExifSize)
{
	outIcc = nullptr; outIccSize = 0;
	outExif = nullptr; outExifSize = 0;
	if (size < 12 || memcmp(data, "RIFF", 4) != 0 || memcmp(data + 8, "WEBP", 4) != 0)
		return;
	size_t off = 12;
	while (off + 8 <= size) {
		const uint8_t* hdr = data + off;
		uint32_t chunkSize = (uint32_t)hdr[4] | ((uint32_t)hdr[5] << 8) | ((uint32_t)hdr[6] << 16) | ((uint32_t)hdr[7] << 24);
		size_t payload = off + 8;
		if (payload + chunkSize > size)
			break;
		if (outIcc == nullptr && memcmp(hdr, "ICCP", 4) == 0) {
			outIcc = data + payload;
			outIccSize = chunkSize;
		} else if (outExif == nullptr && memcmp(hdr, "EXIF", 4) == 0) {
			outExif = data + payload;
			outExifSize = chunkSize;
		}
		if ((outIcc || !CSettingsProvider::This().UseEmbeddedColorProfiles()) && outExif)
			break;
		off = payload + (((size_t)chunkSize + 1) & ~(size_t)1);
	}
}

void* WebpReaderWriter::ReadImage(int& width,
	int& height,
	int& nchannels,
	bool& has_animation,
	int& frame_count,
	int& frame_time,
	void*& exif_chunk,
	bool& outOfMemory,
	const void* buffer,
	int sizebytes,
	bool* has_alpha)
{
	uint8* pPixelData = NULL;
	WebPBitstreamFeatures features;
	width = height = 0;
	nchannels = 4;
	outOfMemory = false;
	exif_chunk = NULL;
	if (has_alpha) *has_alpha = true;

	if (!cache.decoder || !cache.data.bytes) {
		if (WebPGetFeatures((const uint8_t*)buffer, sizebytes, &features) != VP8_STATUS_OK)
			return NULL;
		width = features.width;
		height = features.height;
		if (width <= 0 || height <= 0 || width > MAX_IMAGE_DIMENSION || height > MAX_IMAGE_DIMENSION)
			return NULL;
		if ((double)width * height > MAX_IMAGE_PIXELS) {
			outOfMemory = true;
			return NULL;
		}

		const uint8_t* iccPtr = nullptr, * exifPtr = nullptr;
		size_t iccSize = 0, exifSize = 0;
		ScanWebpMetadataChunks((const uint8_t*)buffer, (size_t)sizebytes, iccPtr, iccSize, exifPtr, exifSize);

		void* transform = NULL;
		if (iccPtr && iccSize > 0 && CSettingsProvider::This().UseEmbeddedColorProfiles())
			transform = ICCProfileTransform::CreateTransform(iccPtr, (unsigned int)iccSize, ICCProfileTransform::FORMAT_BGRA);

		if (exifPtr && exifSize > 8 && exifSize < 65528) {
			exif_chunk = malloc(exifSize + 10);
			if (exif_chunk != NULL) {
				memcpy(exif_chunk, "\xFF\xE1\0\0Exif\0\0", 10);
				*((unsigned short*)exif_chunk + 1) = _byteswap_ushort((unsigned short)(exifSize + 8));
				memcpy((uint8_t*)exif_chunk + 10, exifPtr, exifSize);
			}
		}

		has_animation = features.has_animation != 0;
		if (has_alpha) *has_alpha = (features.has_alpha != 0);
		if (!has_animation) {
			size_t nStride = (size_t)width * nchannels;
			size_t size = (size_t)height * nStride;
			pPixelData = new(std::nothrow) unsigned char[size];
			if (pPixelData == NULL) {
				ICCProfileTransform::DeleteTransform(transform);
				outOfMemory = true;
				return NULL;
			}
			WebPDecoderConfig config;
			WebPInitDecoderConfig(&config);
			config.options.use_threads = 1;
			config.output.colorspace = MODE_BGRA;
			config.output.is_external_memory = 1;
			config.output.u.RGBA.rgba = pPixelData;
			config.output.u.RGBA.stride = (int)nStride;
			config.output.u.RGBA.size = size;
			VP8StatusCode st = WebPDecode((const uint8_t*)buffer, sizebytes, &config);
			WebPFreeDecBuffer(&config.output);
			if (st != VP8_STATUS_OK) {
				ICCProfileTransform::DeleteTransform(transform);
				delete[] pPixelData;
				return NULL;
			}

			// ICCP transform in place
			ICCProfileTransform::DoTransform(transform, pPixelData, pPixelData, width, height);
			ICCProfileTransform::DeleteTransform(transform);

			return pPixelData;
		}

		// Cache WebP data and decoder to keep track of where we are in the file
		DeleteCache();
		WebPAnimDecoderOptions anim_config;
		WebPAnimDecoderOptionsInit(&anim_config);
		anim_config.color_mode = MODE_BGRA;
		uint8_t* cached_webp_bytes = new uint8_t[sizebytes];
		memcpy(cached_webp_bytes, buffer, sizebytes);
		cache.data.bytes = cached_webp_bytes;
		cache.data.size = sizebytes;
		cache.decoder = WebPAnimDecoderNew(&cache.data, &anim_config);
		cache.width = width;
		cache.height = height;
		cache.transform = transform;
		cache.has_alpha = (features.has_alpha != 0);
	} else {
		if (has_alpha) *has_alpha = cache.has_alpha;
	}
	WebPAnimDecoder* decoder = cache.decoder;
	WebPData webp_data = cache.data;
	width = cache.width;
	height = cache.height;

	if (decoder == NULL)
		return NULL;

	// Decode frame
	int timestamp;
	uint8_t* buf;
	if (!WebPAnimDecoderHasMoreFrames(decoder))
		WebPAnimDecoderReset(decoder);
	if (!WebPAnimDecoderGetNext(decoder, &buf, &timestamp))
		return NULL;

	// Set frametime and frame count
	WebPAnimInfo anim_info;
	WebPAnimDecoderGetInfo(decoder, &anim_info);
	frame_count = max(anim_info.frame_count, 1);
	timestamp = max(timestamp, 0);
	if (timestamp < cache.prev_frame_timestamp)
		cache.prev_frame_timestamp = 0;
	frame_time = timestamp - cache.prev_frame_timestamp;
	cache.prev_frame_timestamp = timestamp;

	pPixelData = new(std::nothrow) unsigned char[width * height * nchannels];
	if (pPixelData == NULL) {
		outOfMemory = true;
		return NULL;
	}

	// Try copying with ICCP transform
	if (!ICCProfileTransform::DoTransform(cache.transform, buf, pPixelData, width, height)) {
		// Copy frame to output buffer directly otherwise
		memcpy(pPixelData, buf, width * height * nchannels);
	}

	return pPixelData;

}

void WebpReaderWriter::DeleteCache() {
	WebPAnimDecoderDelete(cache.decoder);
	WebPDataClear(&cache.data);
	ICCProfileTransform::DeleteTransform(cache.transform);
	cache = { 0 };
}

void* WebpReaderWriter::Compress(const void* source,
	int width,
	int height,
	size_t& len,
	int quality,
	bool lossless) {

	uint8* pOutput = NULL;
	if (lossless)
		len = WebPEncodeLosslessBGR((uint8*)source, width, height, Helpers::DoPadding(width * 3, 4), &pOutput);
	else
		len = WebPEncodeBGR((uint8*)source, width, height, Helpers::DoPadding(width * 3, 4), (float)quality, &pOutput);
	return pOutput;
}

void WebpReaderWriter::FreeMemory(void* pointer) {
	free(pointer);
}
