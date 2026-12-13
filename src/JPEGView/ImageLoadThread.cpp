
#include "StdAfx.h"
#include "ImageLoadThread.h"
#include <gdiplus.h>
#include "JPEGImage.h"
#include "MessageDef.h"
#include "Helpers.h"
#include "SettingsProvider.h"
#include "ReaderBMP.h"
#include "ReaderTGA.h"
#include "BasicProcessing.h"
#include "dcraw_mod.h"
#include "TJPEGWrapper.h"
#include "PNGWrapper.h"
#include "JXLWrapper.h"
#include "HEIFWrapper.h"
#include "AVIFWrapper.h"
#include "RAWWrapper.h"
#include "WEBPWrapper.h"
#include "QOIWrapper.h"
#include "PSDWrapper.h"
#include "MemoryMappedFile.h"
#include "MaxImageDef.h"
#include "EXIFReader.h"
#include <immintrin.h>

// AVX2-accelerated alpha blend with early-opaque skip.
// For fully opaque blocks (alpha == 255 for all 8 pixels) we do zero work besides the check.
// Mixed/transparent blocks fall back to scalar per-pixel blend (rare, still faster than doing the math for all).
static inline void AlphaBlendBGRA_AVX2(uint32_t* pixels, size_t count, COLORREF bg) {
	if (count == 0) return;
	const __m256i alphaMask = _mm256_set1_epi32((int)0xFF000000);
	size_t i = 0;
	// process 8 pixels (32 bytes) per iteration
	for (; i + 8 <= count; i += 8) {
		__m256i v = _mm256_loadu_si256((__m256i*)(pixels + i));
		__m256i alphas = _mm256_and_si256(v, alphaMask);
		__m256i cmp = _mm256_cmpeq_epi32(alphas, alphaMask);
		int mask = _mm256_movemask_ps(_mm256_castsi256_ps(cmp));
		if (mask == 0xFF) continue; // all 8 opaque -> no blend needed
		// at least one pixel needs blending -> scalar fallback for this block (rare)
		for (int k = 0; k < 8; k++) pixels[i + k] = Helpers::AlphaBlendBackground(pixels[i + k], bg);
	}
	for (; i < count; i++) pixels[i] = Helpers::AlphaBlendBackground(pixels[i], bg);
}


using namespace Gdiplus;

static unsigned char* alloc(int sizeInBytes) {
	return new(std::nothrow) unsigned char[sizeInBytes];
}

static void dealloc(unsigned char* buffer) {
	delete[] buffer;
}

typedef unsigned char* Allocator(int sizeInBytes);
typedef void Deallocator(unsigned char* buffer);

__declspec(dllimport) unsigned char* __stdcall LoadImageWithWIC(LPCWSTR fileName, Allocator* allocator, Deallocator* deallocator,
	unsigned int* width, unsigned int* height);

// static initializers
volatile int CImageLoadThread::m_curHandle = 0;

/////////////////////////////////////////////////////////////////////////////////////////////
// static helpers
/////////////////////////////////////////////////////////////////////////////////////////////

// Classify image format from in-memory header bytes and filename fallback
static EImageFormat ClassifyImageFormat(const unsigned char* header, size_t nSize, LPCTSTR sFileName) {
	if (header != NULL && nSize >= 2) {
		if (header[0] == 0x42 && header[1] == 0x4d) {
			return IF_WindowsBMP;
		} else if (header[0] == 0xff && header[1] == 0xd8) {
			return IF_JPEG;
		} else if (nSize >= 8 && header[0] == 0x89 && header[1] == 'P' && header[2] == 'N' && header[3] == 'G' &&
			header[4] == 0x0d && header[5] == 0x0a && header[6] == 0x1a && header[7] == 0x0a) {
			return IF_PNG;
		} else if (nSize >= 6 && header[0] == 'G' && header[1] == 'I' && header[2] == 'F' && header[3] == '8' &&
			(header[4] == '7' || header[4] == '9') && header[5] == 'a') {
			return IF_GIF;
		} else if (nSize >= 12 && header[0] == 'R' && header[1] == 'I' && header[2] == 'F' && header[3] == 'F' &&
			header[8] == 'W' && header[9] == 'E' && header[10] == 'B' && header[11] == 'P') {
			return IF_WEBP;
		} else if ((header[0] == 0xff && header[1] == 0x0a) ||
			(nSize >= 12 && memcmp(header, "\x00\x00\x00\x0cJXL\x20\x0d\x0a\x87\x0a", 12) == 0)) {
			return IF_JXL;
		} else if (nSize >= 12 && !memcmp(header + 4, "ftyp", 4)) {
			if (!memcmp(header + 8, "avi", 3))
				return IF_AVIF;
			if (!memcmp(header + 8, "hei", 3) || !memcmp(header + 8, "hev", 3))
				return IF_HEIF;
			if (!memcmp(header + 8, "crx ", 4))
				return IF_CameraRAW;
		} else if (nSize >= 4 && header[0] == 'q' && header[1] == 'o' && header[2] == 'i' && header[3] == 'f') {
			return IF_QOI;
		} else if (nSize >= 4 && header[0] == '8' && header[1] == 'B' && header[2] == 'P' && header[3] == 'S') {
			return IF_PSD;
		}
	} else {
		return IF_Unknown;
	}

	EImageFormat eImageFormat = Helpers::GetImageFormat(sFileName);
	if (eImageFormat != IF_Unknown) {
		return eImageFormat;
	} else if (nSize >= 8 && !memcmp(header + 4, "ftyp", 4)) {
		return IF_AVIF;
	} else if (nSize >= 4 && (!memcmp(header, "II*\0", 4) || !memcmp(header, "MM\0*", 4))) {
		return IF_TIFF;
	}
	return IF_Unknown;
}

static EImageFormat GetImageFormat(LPCTSTR sFileName) {
	FILE *fptr;
	if ((fptr = _tfopen(sFileName, _T("rb"))) == NULL) {
		return Helpers::GetImageFormat(sFileName);
	}
	unsigned char header[16];
	int nSize = (int)fread((void*)header, 1, 16, fptr);
	fclose(fptr);
	return ClassifyImageFormat(header, (size_t)max(0, nSize), sFileName);
}

static int GetEXIFOrientationFast(const void* buffer, int sizebytes) {
	// Fast EXIF orientation extraction to decide whether the image will be
	// auto-rotated. Returns 1..8, or 1 if no EXIF / parse failure.
	// Uses Helpers::FindEXIFBlock + CEXIFReader which already handles
	// TIFF endian, IFD parsing and the thumbnail-orientation guard.
	try {
		void* pExif = Helpers::FindEXIFBlock((void*)buffer, sizebytes);
		if (pExif == NULL) return 1;
		// CEXIFReader expects the APP1 block starting at 0xFF 0xE1.
		CEXIFReader reader(pExif, IF_JPEG);
		if (reader.ImageOrientationPresent()) {
			int ori = reader.GetImageOrientation();
			if (ori >= 1 && ori <= 8) return ori;
		}
	} catch (...) {}
	return 1;
}

static EImageFormat GetBitmapFormat(Gdiplus::Bitmap * pBitmap) {
	GUID guid{ 0 };
	pBitmap->GetRawFormat(&guid);
	if (guid == Gdiplus::ImageFormatBMP) {
		return IF_WindowsBMP;
	} else if (guid == Gdiplus::ImageFormatPNG) {
		return IF_PNG;
	} else if (guid == Gdiplus::ImageFormatGIF) {
		return IF_GIF;
	} else if (guid == Gdiplus::ImageFormatTIFF) {
		return IF_TIFF;
	} else if (guid == Gdiplus::ImageFormatJPEG || guid == Gdiplus::ImageFormatEXIF) {
		return IF_JPEG;
	} else {
		return IF_Unknown;
	}
}

static CJPEGImage* ConvertGDIPlusBitmapToJPEGImage(Gdiplus::Bitmap* pBitmap, int nFrameIndex, void* pEXIFData, 
	__int64 nJPEGHash, bool &isOutOfMemory, bool &isAnimatedGIF) {

	isOutOfMemory = false;
	isAnimatedGIF = false;
	Gdiplus::Status lastStatus = pBitmap->GetLastStatus();
	if (lastStatus != Gdiplus::Ok) {
		isOutOfMemory = lastStatus == Gdiplus::OutOfMemory;
		return NULL;
	}

	if (pBitmap->GetWidth() > MAX_IMAGE_DIMENSION || pBitmap->GetHeight() > MAX_IMAGE_DIMENSION)
	{
		return NULL;
	}
	if ((double)pBitmap->GetWidth() * pBitmap->GetHeight() > MAX_IMAGE_PIXELS)
	{
		isOutOfMemory = true;
		return NULL;
	}

	EImageFormat eImageFormat = GetBitmapFormat(pBitmap);

	// Handle multiframe images.
	// Note that only the first frame dimension is looked at, it is unclear if GDI+ anyway supports image formats with more dimensions
	UINT nDimensions = pBitmap->GetFrameDimensionsCount();
	GUID* pDimensionIDs = new GUID[nDimensions];
	pBitmap->GetFrameDimensionsList(pDimensionIDs, nDimensions);
	int nFrameCount = (nDimensions == 0) ? 1 : pBitmap->GetFrameCount(&pDimensionIDs[0]);
	nFrameIndex = max(0, min(nFrameCount - 1, nFrameIndex));
	int nFrameTimeMs = 100;
	if (nFrameCount > 1) {
		isAnimatedGIF = eImageFormat == IF_GIF;
		int nTagFrameDelaySize = pBitmap->GetPropertyItemSize(PropertyTagFrameDelay);
		if (nTagFrameDelaySize > 0) {
			PropertyItem* pPropertyItem = (PropertyItem*)new char[nTagFrameDelaySize];
			if (pBitmap->GetPropertyItem(PropertyTagFrameDelay, nTagFrameDelaySize, pPropertyItem) == Gdiplus::Ok) {
				nFrameTimeMs = ((long*)pPropertyItem->value)[nFrameIndex] * 10;
			}
			delete[] pPropertyItem;
		}
		GUID pageGuid = (eImageFormat == IF_TIFF) ? FrameDimensionPage : FrameDimensionTime;
		pBitmap->SelectActiveFrame(&pageGuid, nFrameIndex);
	}
	delete[] pDimensionIDs;

	// If there is an alpha channel in the original file we must blit the image onto a background color offscreen
	// bitmap first to achieve proper rendering.
	CJPEGImage* pJPEGImage = NULL;
	Gdiplus::PixelFormat pixelFormat = pBitmap->GetPixelFormat();
	bool bHasAlphaChannel = (pixelFormat & (PixelFormatAlpha | PixelFormatPAlpha));
	Gdiplus::Bitmap* pBmTarget = NULL;
	Gdiplus::Graphics* pBmGraphics = NULL;
	Gdiplus::Bitmap* pBitmapToUse;
	if (bHasAlphaChannel) {
		pBmTarget = new Gdiplus::Bitmap(pBitmap->GetWidth(), pBitmap->GetHeight(), PixelFormat32bppRGB);
		pBmGraphics = new Gdiplus::Graphics(pBmTarget);
		COLORREF bkColor = CSettingsProvider::This().ColorTransparency();
		Gdiplus::SolidBrush bkBrush(Gdiplus::Color(GetRValue(bkColor), GetGValue(bkColor), GetBValue(bkColor)));
		pBmGraphics->FillRectangle(&bkBrush, 0, 0, pBmTarget->GetWidth(), pBmTarget->GetHeight());
		pBmGraphics->DrawImage(pBitmap, 0, 0, pBmTarget->GetWidth(), pBmTarget->GetHeight());
		pBitmapToUse = pBmTarget;
		if (pBmGraphics->GetLastStatus() == Gdiplus::OutOfMemory) {
			isOutOfMemory = true;
			delete pBmGraphics; delete pBmTarget;
			return NULL;
		}
	} else {
		pBitmapToUse = pBitmap;
	}

	Gdiplus::Rect bmRect(0, 0, pBitmap->GetWidth(), pBitmap->GetHeight());
	Gdiplus::BitmapData bmData;
	lastStatus = pBitmapToUse->LockBits(&bmRect, Gdiplus::ImageLockModeRead, PixelFormat32bppRGB, &bmData);
	if (lastStatus == Gdiplus::Ok) {
		assert(bmData.PixelFormat == PixelFormat32bppRGB);
		void* pDIB = CBasicProcessing::ConvertGdiplus32bppRGB(bmRect.Width, bmRect.Height, bmData.Stride, bmData.Scan0);
		if (pDIB != NULL) {
			pJPEGImage = new CJPEGImage(bmRect.Width, bmRect.Height, pDIB, pEXIFData, 4, nJPEGHash, eImageFormat,
				eImageFormat == IF_GIF && nFrameCount > 1, nFrameIndex, nFrameCount, nFrameTimeMs);
		}
		pBitmapToUse->UnlockBits(&bmData);
	} else if (lastStatus == Gdiplus::ValueOverflow) {
		isOutOfMemory = true;
	}

	if (pBmGraphics != NULL && pBmTarget != NULL) {
		delete pBmGraphics;
		delete pBmTarget;
	}

	pBitmap->GetLastStatus(); // reset status

	return pJPEGImage;
}

/////////////////////////////////////////////////////////////////////////////////////////////
// Public
/////////////////////////////////////////////////////////////////////////////////////////////

CImageLoadThread::CImageLoadThread(void) : CWorkThread(true) {
	m_pLastBitmap = NULL;
}

CImageLoadThread::~CImageLoadThread(void) {
	Terminate();
	DeleteCachedGDIBitmap();
	DeleteCachedWebpDecoder();
	DeleteCachedPngDecoder();
	DeleteCachedJxlDecoder();
	DeleteCachedAvifDecoder();
}

int CImageLoadThread::AsyncLoad(LPCTSTR strFileName, int nFrameIndex, const CProcessParams & processParams, HWND targetWnd, HANDLE eventFinished) {
	CRequest* pRequest = new CRequest(strFileName, nFrameIndex, targetWnd, processParams, eventFinished);

	ProcessAsync(pRequest);

	return pRequest->RequestHandle;
}

CImageData CImageLoadThread::GetLoadedImage(int nHandle) {
	Helpers::CAutoCriticalSection criticalSection(m_csList);
	CJPEGImage* imageFound = NULL;
	bool bFailedMemory = false;
	bool bFailedException = false;
	std::list<CRequestBase*>::iterator iter;
	for (iter = m_requestList.begin( ); iter != m_requestList.end( ); iter++ ) {
		CRequest* pRequest = (CRequest*)(*iter);
		if (pRequest->Processed && pRequest->Deleted == false && pRequest->RequestHandle == nHandle) {
			imageFound = pRequest->Image;
			bFailedMemory = pRequest->OutOfMemory;
			bFailedException = pRequest->ExceptionError;
			// only mark as deleted
			pRequest->Deleted = true;
			break;
		}
	}
	return CImageData(imageFound, bFailedMemory, bFailedException);
}

void CImageLoadThread::ReleaseFile(LPCTSTR strFileName) {
	CReleaseFileRequest* pRequest = new CReleaseFileRequest(strFileName);
	ProcessAndWait(pRequest);
}

/////////////////////////////////////////////////////////////////////////////////////////////
// Protected
/////////////////////////////////////////////////////////////////////////////////////////////

// Called on the processing thread
void CImageLoadThread::ProcessRequest(CRequestBase& request) {
	if (request.Type == CReleaseFileRequest::ReleaseFileRequest) {
		CReleaseFileRequest& rq = (CReleaseFileRequest&)request;
		if (rq.FileName == m_sLastFileName) {
			DeleteCachedGDIBitmap();
		}
		if (rq.FileName == m_sLastWebpFileName) {
			DeleteCachedWebpDecoder();
		}
		if (rq.FileName == m_sLastPngFileName) {
			DeleteCachedPngDecoder();
		}
		if (rq.FileName == m_sLastJxlFileName) {
			DeleteCachedJxlDecoder();
		}
		if (rq.FileName == m_sLastAvifFileName) {
			DeleteCachedAvifDecoder();
		}
		return;
	}

	CRequest& rq = (CRequest&)request;
	double dStartTime = Helpers::GetExactTickCount(); 

	// Fast path: check multi-frame caches before touching disk, otherwise map file once
	const void* pMapped = NULL;
	size_t nMappedSize = 0;
	CMemoryMappedFile mmFile;
	EImageFormat eFormat = IF_Unknown;
	const wchar_t* sNameW = (const wchar_t*)rq.FileName;
	if (sNameW == m_sLastWebpFileName) eFormat = IF_WEBP;
	else if (sNameW == m_sLastPngFileName) eFormat = IF_PNG;
	else if (sNameW == m_sLastJxlFileName) eFormat = IF_JXL;
	else if (sNameW == m_sLastAvifFileName) eFormat = IF_AVIF;
	else if (sNameW == m_sLastFileName) eFormat = IF_Unknown;
	else if (mmFile.Open(std::wstring(sNameW))) {
		pMapped = mmFile.Data();
		nMappedSize = mmFile.Size();
		eFormat = ClassifyImageFormat((const unsigned char*)pMapped, nMappedSize, rq.FileName);
	} else {
		eFormat = Helpers::GetImageFormat(rq.FileName);
	}

	// Get image format and read the image
	switch (eFormat) {
		case IF_JPEG :
			DeleteCachedGDIBitmap();
			DeleteCachedWebpDecoder();
			DeleteCachedPngDecoder();
			DeleteCachedJxlDecoder();
			DeleteCachedAvifDecoder();
			ProcessReadJPEGRequest(&rq, pMapped, nMappedSize);
			break;
		case IF_WindowsBMP :
			DeleteCachedGDIBitmap();
			DeleteCachedWebpDecoder();
			DeleteCachedPngDecoder();
			DeleteCachedJxlDecoder();
			DeleteCachedAvifDecoder();
			ProcessReadBMPRequest(&rq, pMapped, nMappedSize);
			break;
		case IF_TGA :
			DeleteCachedGDIBitmap();
			DeleteCachedWebpDecoder();
			DeleteCachedPngDecoder();
			DeleteCachedJxlDecoder();
			DeleteCachedAvifDecoder();
			ProcessReadTGARequest(&rq, pMapped, nMappedSize);
			break;
		case IF_WEBP:
			DeleteCachedGDIBitmap();
			DeleteCachedPngDecoder();
			DeleteCachedJxlDecoder();
			DeleteCachedAvifDecoder();
			ProcessReadWEBPRequest(&rq, pMapped, nMappedSize);
			break;
		case IF_PNG:
			DeleteCachedGDIBitmap();
			DeleteCachedWebpDecoder();
			DeleteCachedJxlDecoder();
			DeleteCachedAvifDecoder();
			ProcessReadPNGRequest(&rq, pMapped, nMappedSize);
			break;
		case IF_JXL:
			DeleteCachedGDIBitmap();
			DeleteCachedWebpDecoder();
			DeleteCachedPngDecoder();
			DeleteCachedAvifDecoder();
			ProcessReadJXLRequest(&rq, pMapped, nMappedSize);
			break;
		case IF_AVIF:
			DeleteCachedGDIBitmap();
			DeleteCachedWebpDecoder();
			DeleteCachedPngDecoder();
			DeleteCachedJxlDecoder();
			ProcessReadAVIFRequest(&rq, pMapped, nMappedSize);
			break;
		case IF_HEIF:
			DeleteCachedGDIBitmap();
			DeleteCachedWebpDecoder();
			DeleteCachedPngDecoder();
			DeleteCachedJxlDecoder();
			DeleteCachedAvifDecoder();
			ProcessReadHEIFRequest(&rq, pMapped, nMappedSize);
			break;
		case IF_PSD:
			DeleteCachedGDIBitmap();
			DeleteCachedWebpDecoder();
			DeleteCachedPngDecoder();
			DeleteCachedJxlDecoder();
			DeleteCachedAvifDecoder();
			ProcessReadPSDRequest(&rq);
			break;
		case IF_CameraRAW:
			DeleteCachedGDIBitmap();
			DeleteCachedWebpDecoder();
			DeleteCachedPngDecoder();
			DeleteCachedJxlDecoder();
			DeleteCachedAvifDecoder();
			ProcessReadRAWRequest(&rq);
			break;
		case IF_QOI:
			DeleteCachedGDIBitmap();
			DeleteCachedWebpDecoder();
			DeleteCachedPngDecoder();
			DeleteCachedJxlDecoder();
			DeleteCachedAvifDecoder();
			ProcessReadQOIRequest(&rq, pMapped, nMappedSize);
			break;
		case IF_WIC:
			DeleteCachedGDIBitmap();
			DeleteCachedWebpDecoder();
			DeleteCachedPngDecoder();
			DeleteCachedJxlDecoder();
			DeleteCachedAvifDecoder();
			ProcessReadWICRequest(&rq);
			break;
		case IF_TIFF:
			DeleteCachedWebpDecoder();
			DeleteCachedPngDecoder();
			DeleteCachedJxlDecoder();
			DeleteCachedAvifDecoder();
			if (!CSettingsProvider::This().UseEmbeddedColorProfiles()) {
				bool simpleSingleTiff = true;
				if (pMapped && nMappedSize >= 16) {
					const uint8_t* tp = (const uint8_t*)pMapped;
					bool le = (tp[0] == 'I' && tp[1] == 'I' && tp[2] == '*' && tp[3] == 0);
					bool be = (tp[0] == 'M' && tp[1] == 'M' && tp[2] == 0 && tp[3] == '*');
					if (le || be) {
						auto rd16 = [le](const uint8_t* q) -> uint16_t { return le ? (uint16_t)(q[0] | (q[1] << 8)) : (uint16_t)((q[0] << 8) | q[1]); };
						auto rd32 = [le](const uint8_t* q) -> uint32_t { return le ? (uint32_t)(q[0] | (q[1] << 8) | (q[2] << 16) | (q[3] << 24)) : (uint32_t)((q[0] << 24) | (q[1] << 16) | (q[2] << 8) | q[3]); };
						uint32_t ifd = rd32(tp + 4);
						if (ifd >= 8 && (size_t)ifd + 2 <= nMappedSize) {
							uint16_t cnt = rd16(tp + ifd);
							if ((size_t)ifd + 2 + (size_t)cnt * 12 + 4 <= nMappedSize) {
								for (uint16_t ti = 0; ti < cnt; ti++) {
									const uint8_t* te = tp + ifd + 2 + (size_t)ti * 12;
									uint16_t tag = rd16(te);
									if (tag == 0x0112) {
										uint32_t v = (rd16(te + 2) == 3) ? rd16(te + 8) : rd32(te + 8);
										if (v != 1) simpleSingleTiff = false;
									} else if (tag == 0x0152) {
										simpleSingleTiff = false;
									}
								}
								if (rd32(tp + ifd + 2 + (size_t)cnt * 12) != 0) simpleSingleTiff = false;
							} else simpleSingleTiff = false;
						} else simpleSingleTiff = false;
					} else simpleSingleTiff = false;
				}
				if (simpleSingleTiff) {
					DeleteCachedGDIBitmap();
					ProcessReadWICRequest(&rq);
					if (rq.Image != NULL) break;
				}
			}
			ProcessReadGDIPlusRequest(&rq);
			break;
		default:
			// try with GDI+
			DeleteCachedWebpDecoder();
			DeleteCachedPngDecoder();
			DeleteCachedJxlDecoder();
			DeleteCachedAvifDecoder();
			ProcessReadGDIPlusRequest(&rq);
			break;
	}
	// Release file mapping before SetLoadTickCount/ProcessImageAfterLoad so mapped pages do not inflate peak WS or stall after load
	mmFile.Close();
		// then process the image if read was successful
	if (rq.Image != NULL) {
		rq.Image->SetLoadTickCount(Helpers::GetExactTickCount() - dStartTime);
		if (!ProcessImageAfterLoad(&rq)) {
			delete rq.Image;
			rq.Image = NULL;
			rq.OutOfMemory = true;
		}
	}
}

// Called on the processing thread
void CImageLoadThread::AfterFinishProcess(CRequestBase& request) {
	if (request.Type == CReleaseFileRequest::ReleaseFileRequest) {
		return;
	}

	CRequest& rq = (CRequest&)request;
	if (rq.TargetWnd != NULL) {
		// post message to window that request has been processed
		::PostMessage(rq.TargetWnd, WM_IMAGE_LOAD_COMPLETED, 0, rq.RequestHandle);
	}
	// Apply any deferred full-size rotation now that the first paint can proceed.
	// The UI window already got its (rotated) DIB from the load path, so this
	// only fixes up the original pixels for later full-size operations and is
	// hidden from the time to first paint. No-op if already applied (e.g. by a
	// zoom/resample on the UI thread).
	if (rq.Image != NULL) {
		rq.Image->EnsureRotationApplied();
	}
}

/////////////////////////////////////////////////////////////////////////////////////////////
// Private
/////////////////////////////////////////////////////////////////////////////////////////////

static void LimitOffsets(CPoint& offsets, CSize clippingSize, const CSize & imageSize) {
	int nMaxOffsetX = (imageSize.cx - clippingSize.cx)/2;
	nMaxOffsetX = max(0, nMaxOffsetX);
	int nMaxOffsetY = (imageSize.cy - clippingSize.cy)/2;
	nMaxOffsetY = max(0, nMaxOffsetY);
	offsets.x = max(-nMaxOffsetX, min(+nMaxOffsetX, offsets.x));
	offsets.y = max(-nMaxOffsetY, min(+nMaxOffsetY, offsets.y));
}

void CImageLoadThread::DeleteCachedGDIBitmap() {
	if (m_pLastBitmap != NULL) {
		delete m_pLastBitmap;
	}
	m_pLastBitmap = NULL;
	m_sLastFileName.Empty();
}

void CImageLoadThread::DeleteCachedWebpDecoder() {
	WebpReaderWriter::DeleteCache();
	m_sLastWebpFileName.Empty();
}

void CImageLoadThread::DeleteCachedPngDecoder() {
	PngReader::DeleteCache();
	m_sLastPngFileName.Empty();
}

void CImageLoadThread::DeleteCachedJxlDecoder() {
	JxlReader::DeleteCache();
	m_sLastJxlFileName.Empty();
}

void CImageLoadThread::DeleteCachedAvifDecoder() {
	// prevent crashing when libavif/dav1d fail or missing
	UINT nPrevErrorMode = SetErrorMode(SEM_FAILCRITICALERRORS);
	try {
		AvifReader::DeleteCache();
	} catch (...) {}
	SetErrorMode(nPrevErrorMode);
	m_sLastAvifFileName.Empty();
}

void CImageLoadThread::ProcessReadJPEGRequest(CRequest * request, const void* mappedData, size_t mappedSize) {
	CMemoryMappedFile mmFile;
	const void* pBuffer = mappedData;
	size_t rawSize = mappedSize;
	if (pBuffer == NULL) {
		if (!mmFile.Open(std::wstring((LPCTSTR)request->FileName))) {
			return;
		}
		pBuffer = mmFile.Data();
		rawSize = mmFile.Size();
	}
	if (rawSize <= 0 || rawSize > MAX_JPEG_FILE_SIZE) {
		request->OutOfMemory = (rawSize > MAX_JPEG_FILE_SIZE);
		return;
	}
	int nFileSize = (int)rawSize;

	try {
		bool bUseGDIPlus = CSettingsProvider::This().ForceGDIPlus() || CSettingsProvider::This().UseEmbeddedColorProfiles();
		if (bUseGDIPlus) {
			HGLOBAL hFileBuffer = ::GlobalAlloc(GMEM_MOVEABLE, nFileSize);
			void* pGDI = (hFileBuffer == NULL) ? NULL : ::GlobalLock(hFileBuffer);
			if (pGDI != NULL) {
				memcpy(pGDI, pBuffer, nFileSize);
				::GlobalUnlock(hFileBuffer);
				IStream* pStream = NULL;
				if (::CreateStreamOnHGlobal(hFileBuffer, TRUE, &pStream) == S_OK) {
					Gdiplus::Bitmap* pBitmap = Gdiplus::Bitmap::FromStream(pStream, CSettingsProvider::This().UseEmbeddedColorProfiles());
					bool isOutOfMemory, isAnimatedGIF;
					request->Image = ConvertGDIPlusBitmapToJPEGImage(pBitmap, 0, Helpers::FindEXIFBlock((void*)pBuffer, nFileSize),
						Helpers::CalculateJPEGFileHash((void*)pBuffer, nFileSize), isOutOfMemory, isAnimatedGIF);
					request->OutOfMemory = request->Image == NULL && isOutOfMemory;
					if (request->Image != NULL) {
						request->Image->SetJPEGComment(Helpers::GetJPEGComment((void*)pBuffer, nFileSize));
					}
				pStream->Release();
					delete pBitmap;
				} else {
					request->OutOfMemory = true;
				}
			}
		}
		if (!bUseGDIPlus || request->OutOfMemory) {
			int nWidth = 0, nHeight = 0, nBPP = 4;
			TJSAMP eChromoSubSampling = TJSAMP_420;
			bool bOutOfMemory = false;

			TJResampleTarget resample;
			memset(&resample, 0, sizeof(resample));
			double dRotation = fabs(request->ProcessParams.RotationParams.Rotation) + fabs(request->ProcessParams.UserRotation);

			int exifRotation = 0;
			if (CSettingsProvider::This().AutoRotateEXIF()) {
				int ori = GetEXIFOrientationFast(pBuffer, nFileSize);
				if (ori == 6) exifRotation = 90;
				else if (ori == 8) exifRotation = 270;
				else if (ori == 3) exifRotation = 180;
			}

			bool bCanStream = fabs(dRotation) < 1e-6 &&
				request->ProcessParams.TargetWidth > 0 && request->ProcessParams.TargetHeight > 0;
			if (bCanStream) {
				resample.clientWidth = request->ProcessParams.TargetWidth;
				resample.clientHeight = request->ProcessParams.TargetHeight;
				resample.zoomMode = request->ProcessParams.AutoZoomMode;
				resample.zoom = request->ProcessParams.Zoom;
				resample.sharpen = request->ProcessParams.ImageProcParams.Sharpen;
				resample.filter = CSettingsProvider::This().DownsamplingFilter();
				resample.rotation = exifRotation;
			}

			void* pPixelData = TurboJpeg::ReadImage(nWidth, nHeight, nBPP, eChromoSubSampling, bOutOfMemory, pBuffer, nFileSize,
				bCanStream ? &resample : NULL);

			if (pPixelData != NULL && (nBPP == 4 || nBPP == 3 || nBPP == 1)) {
				void* pEXIF = Helpers::FindEXIFBlock((void*)pBuffer, nFileSize);
				__int64 hash = Helpers::CalculateJPEGFileHash((void*)pBuffer, nFileSize);

				request->Image = new CJPEGImage(nWidth, nHeight, pPixelData, 
					pEXIF, nBPP, hash, IF_JPEG, false, 0, 1, 0);
				if (resample.pDIB != NULL) {
					request->pendingDIB = resample.pDIB;
					request->pendingFullSize = CSize(resample.targetWidth, resample.targetHeight);
					request->pendingClippedSize = CSize(min(request->ProcessParams.TargetWidth, resample.targetWidth),
						min(request->ProcessParams.TargetHeight, resample.targetHeight));
					request->pendingOffset = request->Image->ConvertOffset(request->pendingFullSize, request->pendingClippedSize, request->ProcessParams.Offsets);
					request->pendingProcFlags = request->ProcessParams.ProcFlags;
					request->pendingImageProcParams = request->ProcessParams.ImageProcParams;
					resample.pDIB = NULL;
				}
				request->Image->SetJPEGComment(Helpers::GetJPEGComment((void*)pBuffer, nFileSize));
				request->Image->SetJPEGChromoSampling(eChromoSubSampling);
			} else if (bOutOfMemory) {
				request->OutOfMemory = true;
			} else {
				delete[] (unsigned char*)pPixelData;
				if (resample.pDIB != NULL) delete[] (unsigned char*)resample.pDIB;
				ProcessReadGDIPlusRequest(request);
			}
		}
	} catch (...) {
		delete request->Image;
		request->Image = NULL;
		request->ExceptionError = true;
	}
}


void CImageLoadThread::ProcessReadBMPRequest(CRequest * request, const void* mappedData, size_t mappedSize) {
	bool bOutOfMemory = false;
	if (mappedData != NULL) {
		request->Image = CReaderBMP::ReadBmpImageFromMemory(mappedData, mappedSize, bOutOfMemory);
	} else {
		request->Image = CReaderBMP::ReadBmpImage(request->FileName, bOutOfMemory);
	}
	if (bOutOfMemory) {
		request->OutOfMemory = true;
	} else if (request->Image == NULL) {
		// probably one of the bitmap formats that can not be read directly, try with GDI+
		ProcessReadGDIPlusRequest(request);
	}
}

void CImageLoadThread::ProcessReadTGARequest(CRequest * request, const void* mappedData, size_t mappedSize) {
	bool bOutOfMemory = false;
	if (mappedData != NULL) {
		request->Image = CReaderTGA::ReadTgaImageFromMemory(mappedData, mappedSize, CSettingsProvider::This().ColorTransparency(), bOutOfMemory);
	} else {
		request->Image = CReaderTGA::ReadTgaImage(request->FileName, CSettingsProvider::This().ColorTransparency(), bOutOfMemory);
	}
	if (bOutOfMemory) {
		request->OutOfMemory = true;
	}
}

void CImageLoadThread::ProcessReadWEBPRequest(CRequest * request, const void* mappedData, size_t mappedSize) {
	bool bUseCachedDecoder = false;
	const wchar_t* sFileName = (const wchar_t*)request->FileName;
	if (sFileName != m_sLastWebpFileName) {
		DeleteCachedWebpDecoder();
	} else {
		bUseCachedDecoder = true;
	}

	CMemoryMappedFile mmFile;
	const void* pBuffer = NULL;
	size_t nFileSize = 0;
	if (!bUseCachedDecoder) {
		if (mappedData != NULL) {
			pBuffer = mappedData;
			nFileSize = mappedSize;
		} else {
			if (!mmFile.Open(std::wstring(sFileName))) return;
			pBuffer = mmFile.Data();
			nFileSize = mmFile.Size();
		}
		if (nFileSize > MAX_WEBP_FILE_SIZE) {
			request->OutOfMemory = true;
			return;
		}
	}
	try {
		if (bUseCachedDecoder || pBuffer != NULL) {
			int nWidth, nHeight;
			bool bHasAnimation = bUseCachedDecoder;
			int nFrameCount = 1;
			int nFrameTimeMs = 0;
			int nBPP;
			void* pEXIFData;
			bool bHasAlpha = true;
			uint8* pPixelData = (uint8*)WebpReaderWriter::ReadImage(nWidth, nHeight, nBPP, bHasAnimation, nFrameCount, nFrameTimeMs, pEXIFData, request->OutOfMemory, pBuffer, (int)nFileSize, &bHasAlpha);
			if (pPixelData && nBPP == 4) {
				if (bHasAlpha) {
					AlphaBlendBGRA_AVX2((uint32_t*)pPixelData, (size_t)nWidth * nHeight, CSettingsProvider::This().ColorTransparency());
				}
				if (bHasAnimation) {
					m_sLastWebpFileName = sFileName;
				}
				request->Image = new CJPEGImage(nWidth, nHeight, pPixelData, pEXIFData, nBPP, 0, IF_WEBP, bHasAnimation, request->FrameIndex, nFrameCount, nFrameTimeMs);
				free(pEXIFData);
			} else {
				delete[] pPixelData;
				DeleteCachedWebpDecoder();
			}
		}
	} catch (...) {
		delete request->Image;
		request->Image = NULL;
	}
}

void CImageLoadThread::ProcessReadPNGRequest(CRequest* request, const void* mappedData, size_t mappedSize) {
	bool bUseCachedDecoder = false;
	const wchar_t* sFileName = (const wchar_t*)request->FileName;
	if (sFileName != m_sLastPngFileName) {
		DeleteCachedPngDecoder();
	} else {
		bUseCachedDecoder = true;
	}

	CMemoryMappedFile mmFile;
	void* pBuffer = NULL;
	size_t nFileSize = 0;
	if (!bUseCachedDecoder) {
		if (mappedData != NULL) {
			pBuffer = (void*)mappedData;
			nFileSize = mappedSize;
		} else {
			if (!mmFile.Open(std::wstring(sFileName))) return;
			pBuffer = (void*)mmFile.Data();
			nFileSize = mmFile.Size();
		}
		if (nFileSize > MAX_PNG_FILE_SIZE) { request->OutOfMemory = true; return; }
	}
	try {
		if (bUseCachedDecoder || pBuffer != NULL) {
			int nWidth = 0, nHeight = 0, nBPP = 0, nFrameCount = 1, nFrameTimeMs = 0;
			bool bHasAnimation = false;
			bool bHasAlpha = true;
			uint8* pPixelData = NULL;
			void* pEXIFData = NULL;

			bool bUseGDIPlus = CSettingsProvider::This().ForceGDIPlus() || CSettingsProvider::This().UseEmbeddedColorProfiles();
			if (bUseCachedDecoder || !bUseGDIPlus || PngReader::MustUseInternalDecoder(pBuffer, nFileSize))
				pPixelData = (uint8*)PngReader::ReadImage(nWidth, nHeight, nBPP, bHasAnimation, nFrameCount, nFrameTimeMs, pEXIFData, request->OutOfMemory, pBuffer, nFileSize, &bHasAlpha);

			if (pPixelData != NULL) {
				if (bHasAnimation)
					m_sLastPngFileName = sFileName;
				if (bHasAlpha) {
					AlphaBlendBGRA_AVX2((uint32_t*)pPixelData, (size_t)nWidth * nHeight, CSettingsProvider::This().ColorTransparency());
				}
				request->Image = new CJPEGImage(nWidth, nHeight, pPixelData, pEXIFData, 4, 0, IF_PNG, bHasAnimation, request->FrameIndex, nFrameCount, nFrameTimeMs);
			} else {
				DeleteCachedPngDecoder();
				HGLOBAL hFileBuffer = NULL;
				void* pCopy = NULL;
				if (pBuffer && nFileSize > 0) {
					hFileBuffer = ::GlobalAlloc(GMEM_MOVEABLE, nFileSize);
					pCopy = hFileBuffer ? ::GlobalLock(hFileBuffer) : NULL;
					if (pCopy) { memcpy(pCopy, pBuffer, nFileSize); ::GlobalUnlock(hFileBuffer); }
				}
				IStream* pStream = NULL;
				if (hFileBuffer && pCopy && ::CreateStreamOnHGlobal(hFileBuffer, TRUE, &pStream) == S_OK) {
					Gdiplus::Bitmap* pBitmap = Gdiplus::Bitmap::FromStream(pStream, CSettingsProvider::This().UseEmbeddedColorProfiles());
					bool isOutOfMemory, isAnimatedGIF;
					pEXIFData = PngReader::GetEXIFBlock(pBuffer, nFileSize);
					request->Image = ConvertGDIPlusBitmapToJPEGImage(pBitmap, 0, pEXIFData, 0, isOutOfMemory, isAnimatedGIF);
					request->OutOfMemory = request->Image == NULL && isOutOfMemory;
					pStream->Release();
					delete pBitmap;
				} else {
					if (hFileBuffer) ::GlobalFree(hFileBuffer);
					request->OutOfMemory = true;
				}
			}
			free(pEXIFData);
		}
	}
	catch (...) {
		delete request->Image;
		request->Image = NULL;
		request->ExceptionError = true;
	}
}

void CImageLoadThread::ProcessReadJXLRequest(CRequest* request, const void* mappedData, size_t mappedSize) {
	bool bUseCachedDecoder = false;
	const wchar_t* sFileName = (const wchar_t*)request->FileName;
	if (sFileName != m_sLastJxlFileName) {
		DeleteCachedJxlDecoder();
	} else {
		bUseCachedDecoder = true;
	}

	CMemoryMappedFile mmFile;
	const void* pBuffer = NULL;
	size_t nFileSize = 0;
	if (!bUseCachedDecoder) {
		if (mappedData != NULL) {
			pBuffer = mappedData;
			nFileSize = mappedSize;
		} else {
			if (!mmFile.Open(std::wstring(sFileName))) return;
			pBuffer = mmFile.Data();
			nFileSize = mmFile.Size();
		}
		if (nFileSize > MAX_JXL_FILE_SIZE) {
			request->OutOfMemory = true;
			return;
		}
	}
	UINT nPrevErrorMode = SetErrorMode(SEM_FAILCRITICALERRORS);
	try {
		if (bUseCachedDecoder || pBuffer != NULL) {
			int nWidth = 0, nHeight = 0, nBPP = 0, nFrameCount = 1, nFrameTimeMs = 0;
			bool bHasAnimation = false;
			bool bHasAlpha = true;
			void* pEXIFData;
			uint8* pPixelData = (uint8*)JxlReader::ReadImage(nWidth, nHeight, nBPP, bHasAnimation, nFrameCount, nFrameTimeMs, pEXIFData, request->OutOfMemory, pBuffer, (int)nFileSize, &bHasAlpha);
			if (pPixelData != NULL) {
				if (bHasAnimation)
					m_sLastJxlFileName = sFileName;
				if (bHasAlpha) {
					AlphaBlendBGRA_AVX2((uint32_t*)pPixelData, (size_t)nWidth * nHeight, CSettingsProvider::This().ColorTransparency());
				}
				request->Image = new CJPEGImage(nWidth, nHeight, pPixelData, pEXIFData, 4, 0, IF_JXL, bHasAnimation, request->FrameIndex, nFrameCount, nFrameTimeMs);
				free(pEXIFData);
			} else {
				DeleteCachedJxlDecoder();
			}
		}
	}
	catch (...) {
		delete request->Image;
		request->Image = NULL;
		request->ExceptionError = true;
	}
	SetErrorMode(nPrevErrorMode);
}

void CImageLoadThread::ProcessReadAVIFRequest(CRequest* request, const void* mappedData, size_t mappedSize) {
	bool bSuccess = false;
	bool bUseCachedDecoder = false;
	const wchar_t* sFileName = (const wchar_t*)request->FileName;
	if (sFileName != m_sLastAvifFileName) {
		DeleteCachedAvifDecoder();
	} else {
		bUseCachedDecoder = true;
	}

	CMemoryMappedFile mmFile;
	const void* pBuffer = NULL;
	size_t nFileSize = 0;
	if (!bUseCachedDecoder) {
		if (mappedData != NULL) {
			pBuffer = mappedData;
			nFileSize = mappedSize;
		} else {
			if (!mmFile.Open(std::wstring(sFileName))) return;
			pBuffer = mmFile.Data();
			nFileSize = mmFile.Size();
		}
		if (nFileSize > MAX_HEIF_FILE_SIZE) {
			request->OutOfMemory = true;
			return;
		}
	}
	UINT nPrevErrorMode = SetErrorMode(SEM_FAILCRITICALERRORS);
	try {
		if (bUseCachedDecoder || pBuffer != NULL) {
			int nWidth = 0, nHeight = 0, nBPP = 0, nFrameCount = 1, nFrameTimeMs = 0;
			bool bHasAnimation = false;
			bool bHasAlpha = true;
			void* pEXIFData;
			uint8* pPixelData = (uint8*)AvifReader::ReadImage(nWidth, nHeight, nBPP, bHasAnimation, request->FrameIndex,
				nFrameCount, nFrameTimeMs, pEXIFData, request->OutOfMemory, pBuffer, (int)nFileSize, &bHasAlpha);
			if (pPixelData != NULL) {
				if (bHasAnimation)
					m_sLastAvifFileName = sFileName;
				if (bHasAlpha) {
					AlphaBlendBGRA_AVX2((uint32_t*)pPixelData, (size_t)nWidth * nHeight, CSettingsProvider::This().ColorTransparency());
				}
				request->Image = new CJPEGImage(nWidth, nHeight, pPixelData, pEXIFData, 4, 0, IF_AVIF, bHasAnimation, request->FrameIndex, nFrameCount, nFrameTimeMs);
				free(pEXIFData);
				bSuccess = true;
			} else {
				DeleteCachedAvifDecoder();
			}
		}
	}
	catch (...) {
		delete request->Image;
		request->Image = NULL;
		request->ExceptionError = true;
	}
	SetErrorMode(nPrevErrorMode);
	if (!bSuccess)
		return ProcessReadHEIFRequest(request, pBuffer, nFileSize);
}

void CImageLoadThread::ProcessReadHEIFRequest(CRequest* request, const void* mappedData, size_t mappedSize) {
	CMemoryMappedFile mmFile;
	const void* pBuffer = mappedData;
	size_t rawSize = mappedSize;
	if (pBuffer == NULL) {
		if (!mmFile.Open(std::wstring((LPCTSTR)request->FileName))) {
			return;
		}
		pBuffer = mmFile.Data();
		rawSize = mmFile.Size();
	}
	if (rawSize <= 0 || rawSize > MAX_HEIF_FILE_SIZE) {
		request->OutOfMemory = (rawSize > MAX_HEIF_FILE_SIZE);
		return;
	}
	int nFileSize = (int)rawSize;

	UINT nPrevErrorMode = SetErrorMode(SEM_FAILCRITICALERRORS);
	try {
		int nWidth = 0, nHeight = 0, nBPP = 4, nFrameCount = 1, nFrameTimeMs = 0;
		void* pEXIFData = NULL;
		bool bHasAlpha = false;
		uint8* pPixelData = (uint8*)HeifReader::ReadImage(nWidth, nHeight, nBPP, nFrameCount, pEXIFData, request->OutOfMemory, bHasAlpha, request->FrameIndex, pBuffer, nFileSize);
		if (pPixelData != NULL) {
			COLORREF transColor = CSettingsProvider::This().ColorTransparency();
			if (bHasAlpha && transColor != 0) {
				AlphaBlendBGRA_AVX2((uint32_t*)pPixelData, (size_t)nWidth * nHeight, transColor);
			}

			request->Image = new CJPEGImage(nWidth, nHeight, pPixelData, pEXIFData, nBPP, 0, IF_HEIF, false, request->FrameIndex, nFrameCount, nFrameTimeMs);
			free(pEXIFData);
		}
	} catch(heif::Error he) {
		delete request->Image;
		request->Image = NULL;
	} catch (...) {
		delete request->Image;
		request->Image = NULL;
		request->ExceptionError = true;
	}
	SetErrorMode(nPrevErrorMode);
}

void CImageLoadThread::ProcessReadPSDRequest(CRequest* request) {
	request->Image = PsdReader::ReadImage(request->FileName, request->OutOfMemory);
	if (request->Image == NULL && !request->OutOfMemory) {
		request->Image = PsdReader::ReadThumb(request->FileName, request->OutOfMemory);
	}
}

void CImageLoadThread::ProcessReadQOIRequest(CRequest* request, const void* mappedData, size_t mappedSize) {
	CMemoryMappedFile mmFile;
	const void* pBuffer = mappedData;
	size_t rawSize = mappedSize;
	if (pBuffer == NULL) {
		if (!mmFile.Open(std::wstring((LPCTSTR)request->FileName))) {
			return;
		}
		pBuffer = mmFile.Data();
		rawSize = mmFile.Size();
	}
	if (rawSize <= 0 || rawSize > MAX_PNG_FILE_SIZE) {
		request->OutOfMemory = (rawSize > MAX_PNG_FILE_SIZE);
		return;
	}
	try {
		int nWidth, nHeight, nBPP;
		bool bHasAlpha = true;
		void* pPixelData = QoiReaderWriter::ReadImage(nWidth, nHeight, nBPP, request->OutOfMemory, pBuffer, (int)rawSize, &bHasAlpha);
		if (pPixelData != NULL) {
			if (nBPP == 4 && bHasAlpha) {
				AlphaBlendBGRA_AVX2((uint32_t*)pPixelData, (size_t)nWidth * nHeight, CSettingsProvider::This().ColorTransparency());
			}
			request->Image = new CJPEGImage(nWidth, nHeight, pPixelData, NULL, nBPP, 0, IF_QOI, false, 0, 1, 0);
		}
	} catch (...) {
		delete request->Image;
		request->Image = NULL;
		request->ExceptionError = true;
	}
}

void CImageLoadThread::ProcessReadRAWRequest(CRequest * request) {
	bool bOutOfMemory = false;
	try {
		int fullsize = CSettingsProvider::This().DisplayFullSizeRAW();

		// Try with libraw
		UINT nPrevErrorMode = SetErrorMode(SEM_FAILCRITICALERRORS);
		try {
			if (fullsize == 2 || fullsize == 3) {
				request->Image = RawReader::ReadImage(request->FileName, bOutOfMemory, fullsize == 2);
			}
			if (request->Image == NULL && fullsize == 2) {
				request->Image = CReaderRAW::ReadRawImage(request->FileName, bOutOfMemory);
			}
			if (request->Image == NULL) {
				request->Image = RawReader::ReadImage(request->FileName, bOutOfMemory, fullsize == 0 || fullsize == 3);
			}
		} catch (...) {
			// libraw.dll not found or VC++ Runtime not installed
		}
		SetErrorMode(nPrevErrorMode);

		// Try with dcraw_mod
		if (request->Image == NULL && fullsize != 1 && fullsize != 2) {
			request->Image = CReaderRAW::ReadRawImage(request->FileName, bOutOfMemory);
		}
	} catch (...) {
		delete request->Image;
		request->Image = NULL;
	}
	if (bOutOfMemory) {
		request->OutOfMemory = true;
	}
}

void CImageLoadThread::ProcessReadGDIPlusRequest(CRequest * request) {
	const wchar_t* sFileName;
	sFileName = (const wchar_t*)request->FileName;

	Gdiplus::Bitmap* pBitmap = NULL;
	if (sFileName == m_sLastFileName) {
		pBitmap = m_pLastBitmap;
	} else {
		DeleteCachedGDIBitmap();
		m_pLastBitmap = pBitmap = new Gdiplus::Bitmap(sFileName, CSettingsProvider::This().UseEmbeddedColorProfiles());
		m_sLastFileName = sFileName;
	}
	bool isOutOfMemory, isAnimatedGIF;
	request->Image = ConvertGDIPlusBitmapToJPEGImage(pBitmap, request->FrameIndex, NULL, 0, isOutOfMemory, isAnimatedGIF);
	request->OutOfMemory = request->Image == NULL && isOutOfMemory;
	if (!isAnimatedGIF) {
		DeleteCachedGDIBitmap();
	}
}

void CImageLoadThread::ProcessReadWICRequest(CRequest* request) {
	const wchar_t* sFileName;
	sFileName = (const wchar_t*)request->FileName;

	try {
		uint32 nWidth, nHeight;
		unsigned char* pDIB = LoadImageWithWIC(sFileName, &alloc, &dealloc, &nWidth, &nHeight);
		if (pDIB != NULL) {
			request->Image = new CJPEGImage(nWidth, nHeight, pDIB, NULL, 4, 0, IF_WIC, false, 0, 1, 0);
		}
	} catch (...) {
		// fatal error in WIC
	}
}

bool CImageLoadThread::ProcessImageAfterLoad(CRequest * request) {
	// set process parameters depending on filename
	request->Image->SetFileDependentProcessParams(request->FileName, &(request->ProcessParams));

	// First do rotation, this maybe modifies the width and height
	if (!request->Image->VerifyRotation(CRotationParams(request->ProcessParams.RotationParams, request->ProcessParams.RotationParams.Rotation + request->ProcessParams.UserRotation))) {
		// Clean up pending DIB on failure
		if (request->pendingDIB) { delete[] (unsigned char*)request->pendingDIB; request->pendingDIB = NULL; }
		return false;
	}

	// Do nothing (except rotation) if processing after load turned off
	if (GetProcessingFlag(request->ProcessParams.ProcFlags, PFLAG_NoProcessingAfterLoad)) {
		if (request->pendingDIB) { delete[] (unsigned char*)request->pendingDIB; request->pendingDIB = NULL; }
		return true;
	}

	int nWidth = request->Image->OrigWidth();
	int nHeight = request->Image->OrigHeight();

	double dZoom = request->ProcessParams.Zoom;
	CSize newSize;
	if (dZoom < 0.0) {
		newSize = Helpers::GetImageRect(nWidth, nHeight, 
			request->ProcessParams.TargetWidth, request->ProcessParams.TargetHeight, request->ProcessParams.AutoZoomMode, dZoom);
	} else {
		newSize = CSize((int)(nWidth*dZoom + 0.5), (int)(nHeight*dZoom + 0.5));
	}

	newSize.cx = max(1, min(65535, newSize.cx));
	newSize.cy = max(1, min(65535, newSize.cy)); // max size must not be bigger than this after zoom

	// clip to target rectangle
	CSize clippedSize(min(request->ProcessParams.TargetWidth, newSize.cx), 
		min(request->ProcessParams.TargetHeight, newSize.cy));

	LimitOffsets(request->ProcessParams.Offsets, CSize(request->ProcessParams.TargetWidth, request->ProcessParams.TargetHeight), newSize);

	// If the parallel decode already produced a correctly sized DIB for the
	// final (post-rotation) target, adopt it directly and avoid the second
	// resample that previously made portrait ~1.9x slower. The pending DIB
	// was produced in ProcessReadJPEGRequest's late path with rotation-aware
	// sizing (final 720x1080 for orient 8, not transposed 1619x1080).
	if (request->pendingDIB != NULL) {
		// pendingFullSize was computed from resample.targetWidth/Height which
		// is already the final rotated size when exifRotation was set.
		bool bSizeMatch = (request->pendingFullSize == newSize && request->pendingClippedSize == clippedSize);
		// Also check that the pending offset matches the current offset (0,0 for fit)
		CPoint expectedOffset = request->Image->ConvertOffset(newSize, clippedSize, request->ProcessParams.Offsets);
		bool bOffsetMatch = (request->pendingOffset == expectedOffset);
		// The resample itself only depends on sharpen/filter, not on
		// LightenShadows/LDC. The pending params were captured before
		// SetFileDependentProcessParams updated LightenShadows, so we only
		// require sharpen to match. This allows the late DIB (sharpen 0) to be
		// reused even when LightenShadows differs.
		bool bSharpenMatch = fabs(request->pendingImageProcParams.Sharpen - request->ProcessParams.ImageProcParams.Sharpen) < 1e-6;
		if (bSizeMatch && bOffsetMatch && bSharpenMatch) {
			// Adopt the already resampled final DIB. This keeps the
			// late resample's work (which was hidden inside decode) and
			// makes the post-process only the LUT/LDC (a few ms) instead of
			// a full 117ms resample.
			request->Image->AdoptPreResampledDIB(request->pendingDIB, newSize, clippedSize, expectedOffset, 0.0,
				request->ProcessParams.ImageProcParams, request->ProcessParams.ProcFlags);
			request->pendingDIB = NULL;
			// Now apply LUT/LDC if needed via a lightweight GetDIB that will
			// be a cache hit for the resample and only do the LUT.
			CPoint offset2 = request->Image->ConvertOffset(newSize, clippedSize, request->ProcessParams.Offsets);
			void* pD = request->Image->GetDIB(newSize, clippedSize, offset2,
				request->ProcessParams.ImageProcParams, request->ProcessParams.ProcFlags);
			return pD != NULL;
		}
		// Size/params mismatch: the pending DIB is for a different target
		// (e.g. window resized between decode start and post). Discard it and
		// fall through to normal GetDIB which will resample correctly.
		delete[] (unsigned char*)request->pendingDIB;
		request->pendingDIB = NULL;
	}

	// this will process the image and cache the processed DIB in the CJPEGImage instance
	CPoint offsetInImage = request->Image->ConvertOffset(newSize, clippedSize, request->ProcessParams.Offsets);
	return NULL != request->Image->GetDIB(newSize, clippedSize, offsetInImage,
		request->ProcessParams.ImageProcParams, request->ProcessParams.ProcFlags);
}
