#include "StdAfx.h"
#include "ReaderBMP.h"
#include "JPEGImage.h"
#include "Helpers.h"
#include "BasicProcessing.h"
#include "MaxImageDef.h"
#include "ProcessorCount.h"

//////////////////////////////////////////////////////////////////////////////////
// BITMAP reading

struct BMHEADER {
	unsigned short int type;                 /* Magic identifier            */
	unsigned int size;                       /* File size in bytes          */
	unsigned short int reserved1, reserved2;
	unsigned int offset;                     /* Offset to image data, bytes */
};

struct BMINFOHEADER {
	unsigned int size;               /* Header size in bytes      */
	int width,height;                /* Width and height of image */
	unsigned short int planes;       /* Number of color planes    */
	unsigned short int bits;         /* Bits per pixel            */
	unsigned int compression;        /* Compression type          */
	unsigned int imagesize;          /* Image size in bytes       */
	int xresolution,yresolution;     /* Pixels per meter          */
	unsigned int ncolors;            /* Number of colors          */
	unsigned int importantcolors;    /* Important colors          */
};

static void ReadUShort(FILE* file, uint16* pUShort) {
	fread(pUShort, sizeof(uint16), 1, file);
}

static void ReadUInt(FILE* file, uint32* pUInt) {
	fread(pUInt, sizeof(uint32), 1, file);
}

CJPEGImage* CReaderBMP::ReadBmpImageFromMemory(const void* buffer, size_t sizeBytes, bool& bOutOfMemory) {
	bOutOfMemory = false;
	if (!buffer || sizeBytes < 14 + sizeof(BMINFOHEADER)) return NULL;
	const uint8* pBuf = (const uint8*)buffer;

	BMHEADER header;
	memcpy(&header.type, pBuf, 2);
	memcpy(&header.size, pBuf + 2, 4);
	memcpy(&header.reserved1, pBuf + 6, 2);
	memcpy(&header.reserved2, pBuf + 8, 2);
	memcpy(&header.offset, pBuf + 10, 4);

	BMINFOHEADER infoheader;
	memcpy(&infoheader, pBuf + 14, sizeof(BMINFOHEADER));

	if (infoheader.bits != 24 && infoheader.bits != 32 && infoheader.bits != 8) return NULL;
	if (infoheader.width > MAX_IMAGE_DIMENSION || infoheader.width <= 0 || abs(infoheader.height) > MAX_IMAGE_DIMENSION) return NULL;
	if ((double)infoheader.width * abs(infoheader.height) > MAX_IMAGE_PIXELS) {
		bOutOfMemory = true;
		return NULL;
	}

	uint8 palette[4 * 256];
	if (infoheader.bits == 8) {
		size_t palOff = (size_t)infoheader.size + 14;
		if (palOff + 256 * 4 > sizeBytes) return NULL;
		memcpy(palette, pBuf + palOff, 256 * 4);
	}

	bool bFlipped;
	if (infoheader.height < 0) {
		infoheader.height = -infoheader.height;
		bFlipped = false;
	} else {
		bFlipped = true;
	}

	int bytesPerPixel = infoheader.bits / 8;
	int paddedWidth = Helpers::DoPadding(infoheader.width * bytesPerPixel, 4);
	size_t fileSizeBytes = (size_t)infoheader.height * (size_t)paddedWidth;
	if (fileSizeBytes == 0 || fileSizeBytes > MAX_BMP_FILE_SIZE) {
		bOutOfMemory = fileSizeBytes > MAX_BMP_FILE_SIZE;
		return NULL;
	}
	if ((size_t)header.offset + fileSizeBytes > sizeBytes) return NULL;

	uint8* pDest = new(std::nothrow) uint8[fileSizeBytes];
	if (pDest == NULL) {
		bOutOfMemory = true;
		return NULL;
	}

	const uint8* pSrc = pBuf + header.offset;
	if (!bFlipped) {
		memcpy(pDest, pSrc, fileSizeBytes);
	} else {
		// Fill destination ascending so virtual-alloc zero-fill faults stay forward-sequential
		const int h = infoheader.height;
		const int workers = min(6, (int)ProcessorCount::Available());
		#pragma omp parallel for schedule(static) num_threads(workers) if (fileSizeBytes >= (1 << 20))
		for (int nLine = 0; nLine < h; nLine++) {
			memcpy(pDest + (size_t)nLine * (size_t)paddedWidth,
				pSrc + (size_t)(h - 1 - nLine) * (size_t)paddedWidth,
				(size_t)paddedWidth);
		}
	}

	if (infoheader.bits == 8) {
		uint8* pTemp = (uint8*)CBasicProcessing::Convert8bppTo32bppDIB(infoheader.width, infoheader.height, pDest, palette);
		delete[] pDest;
		pDest = pTemp;
		infoheader.bits = 32;
	}

	CJPEGImage* pImage = (pDest == NULL) ? NULL : new CJPEGImage(infoheader.width, infoheader.height, pDest, NULL, infoheader.bits / 8,
		0, IF_WindowsBMP, false, 0, 1, 0);
	bOutOfMemory = pImage == NULL;
	return pImage;
}

CJPEGImage* CReaderBMP::ReadBmpImage(LPCTSTR strFileName, bool& bOutOfMemory) {
	BMHEADER header;
	BMINFOHEADER infoheader;
	FILE *fptr;

	bOutOfMemory = false;

	/* Open file */
	if ((fptr = _tfopen(strFileName,_T("rb"))) == NULL) {
		return NULL;
	}

	/* Read the header */
	ReadUShort(fptr,&header.type);
	ReadUInt(fptr,&header.size);
	ReadUShort(fptr,&header.reserved1);
	ReadUShort(fptr,&header.reserved2);
	ReadUInt(fptr,&header.offset);

	/* Read and check the information header */
	if (fread(&infoheader,sizeof(BMINFOHEADER),1,fptr) != 1) {
		fclose(fptr);
		return NULL;
	}
	/* Only 24 and 32 bpp */
	if (infoheader.bits != 24 && infoheader.bits != 32 && infoheader.bits != 8) {
		fclose(fptr);
		return NULL;
	}
	/* Not too big files */
	if (infoheader.width > MAX_IMAGE_DIMENSION || infoheader.width <= 0 || abs(infoheader.height) > MAX_IMAGE_DIMENSION) {
		fclose(fptr);
		return NULL;
	}
	if ((double)infoheader.width * abs(infoheader.height) > MAX_IMAGE_PIXELS) {
		fclose(fptr);
		bOutOfMemory = true;
		return NULL;
	}

	// read palette for 8 bpp DIBs
	uint8 palette[4*256];
	if (infoheader.bits == 8) {
		fseek(fptr, infoheader.size + 14, SEEK_SET);
		if (fread(palette, 256*4, 1, fptr) != 1) {
			fclose(fptr);
			return NULL;
		}
	}

	/* Seek to the start of the image data */
	fseek(fptr,header.offset,SEEK_SET);

	// DIBs are normally stored flipped vertically (meaning they are stored bottom-up)
	bool bFlipped;
	if (infoheader.height < 0) {
		infoheader.height = -infoheader.height;
		bFlipped = false;
	} else {
		bFlipped = true;
	}

	int bytesPerPixel = infoheader.bits/8;
	int paddedWidth = Helpers::DoPadding(infoheader.width*bytesPerPixel, 4);
	int fileSizeBytes = infoheader.height*paddedWidth;
	if (fileSizeBytes <= 0 || fileSizeBytes > MAX_BMP_FILE_SIZE) {
		fclose(fptr);
		bOutOfMemory = fileSizeBytes > MAX_BMP_FILE_SIZE;
		return NULL; // corrupt or manipulated header
	}

	uint8* pDest = new(std::nothrow) uint8[fileSizeBytes];
	if (pDest == NULL) {
		fclose(fptr);
		bOutOfMemory = true;
		return NULL;
	}
	uint8* pStart = bFlipped ? pDest + paddedWidth*(infoheader.height-1) : pDest;
	for (int nLine = 0; nLine < infoheader.height; nLine++) {
		if (paddedWidth != fread(pStart, 1, paddedWidth, fptr)) {
			delete[] pDest;
			fclose(fptr);
			return NULL;
		}
		pStart = pStart + (bFlipped ? -paddedWidth : paddedWidth);
	}

	// Convert 8 bpp DIBs
	if (infoheader.bits == 8) {
		uint8* pTemp = (uint8*)CBasicProcessing::Convert8bppTo32bppDIB(infoheader.width, infoheader.height, pDest, palette);
		delete[] pDest;
		pDest = pTemp;
		infoheader.bits = 32;
	}

	// The CJPEGImage object gets ownership of the memory in pDest
	CJPEGImage* pImage = (pDest == NULL) ? NULL : new CJPEGImage(infoheader.width, infoheader.height, pDest, NULL, infoheader.bits/8, 
		0, IF_WindowsBMP, false, 0, 1, 0);

	fclose(fptr);

	bOutOfMemory = pImage == NULL;

	return pImage;
}