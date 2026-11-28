#include "picture.hpp"
#include "util.hpp"

#include <windows.h>
#include <wincodec.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>

namespace mapcover {

namespace {

// An animated GIF is composed on a full-size canvas (twice, for disposal 3): at most 4096 x 4096.
constexpr size_t MAX_CANVAS = (size_t)4096 * 4096;

template<class T> struct Com {
	T *p = nullptr;
	Com() = default;
	Com(const Com &) = delete;
	Com &operator=(const Com &) = delete;
	~Com()
	{
		if (p)
			p->Release();
	}
	T **put() { return &p; }
	T *operator->() const { return p; }
	explicit operator bool() const { return p != nullptr; }
};

unsigned meta_uint(IWICMetadataQueryReader *r, const wchar_t *name, unsigned dflt)
{
	if (!r)
		return dflt;
	PROPVARIANT v;
	PropVariantInit(&v);
	unsigned out = dflt;
	if (SUCCEEDED(r->GetMetadataByName(name, &v))) {
		if (v.vt == VT_UI1)
			out = v.bVal;
		else if (v.vt == VT_UI2)
			out = v.uiVal;
		else if (v.vt == VT_UI4)
			out = v.ulVal;
	}
	PropVariantClear(&v);
	return out;
}

// src (any WIC source) -> w x h premultiplied BGRA, scaled with the Fant filter if needed.
bool copy_scaled(IWICImagingFactory *f, IWICBitmapSource *src, int w, int h, std::vector<uint8_t> &out)
{
	Com<IWICFormatConverter> conv;
	if (FAILED(f->CreateFormatConverter(conv.put())) ||
	    FAILED(conv->Initialize(src, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
				    WICBitmapPaletteTypeMedianCut)))
		return false;
	UINT sw = 0, sh = 0;
	conv->GetSize(&sw, &sh);
	IWICBitmapSource *from = conv.p;
	Com<IWICBitmapScaler> scaler;
	if ((int)sw != w || (int)sh != h) {
		if (FAILED(f->CreateBitmapScaler(scaler.put())) ||
		    FAILED(scaler->Initialize(conv.p, (UINT)w, (UINT)h, WICBitmapInterpolationModeFant)))
			return false;
		from = scaler.p;
	}
	out.assign((size_t)w * h * 4, 0);
	return SUCCEEDED(from->CopyPixels(nullptr, (UINT)w * 4, (UINT)out.size(), out.data()));
}

Picture decode(IWICImagingFactory *f, const std::string &path, const std::atomic<bool> *stop, int max_side,
	       size_t max_bytes)
{
	Picture pic;
	Com<IWICBitmapDecoder> dec;
	if (FAILED(f->CreateDecoderFromFilename(widen(path).c_str(), nullptr, GENERIC_READ,
						WICDecodeMetadataCacheOnDemand, dec.put()))) {
		pic.error = "Windows can't open this picture";
		return pic;
	}
	GUID container{};
	dec->GetContainerFormat(&container);
	bool gif = container == GUID_ContainerFormatGif;
	UINT count = 0;
	dec->GetFrameCount(&count);
	if (count == 0) {
		pic.error = "the picture is empty";
		return pic;
	}
	if (!gif)
		count = 1; // (a TIFF's other pages: not an animation)
	count = std::min(count, 1000u);

	// the canvas (a GIF's frames sit on its logical screen)
	Com<IWICBitmapFrameDecode> first;
	if (FAILED(dec->GetFrame(0, first.put()))) {
		pic.error = "Windows can't read this picture";
		return pic;
	}
	UINT cw = 0, ch = 0;
	first->GetSize(&cw, &ch);
	if (gif) {
		Com<IWICMetadataQueryReader> gm;
		dec->GetMetadataQueryReader(gm.put());
		cw = std::max(cw, meta_uint(gm.p, L"/logscrdesc/Width", cw));
		ch = std::max(ch, meta_uint(gm.p, L"/logscrdesc/Height", ch));
	}
	if (cw == 0 || ch == 0) {
		pic.error = "the picture is empty";
		return pic;
	}
	if (cw > 16384 || ch > 16384 || (count > 1 && (size_t)cw * ch > MAX_CANVAS)) {
		pic.error = "the picture is too big";
		pic.too_big = true;
		return pic;
	}
	double s = std::min(1.0, (double)max_side / std::max(cw, ch));
	if (count > 1)
		s = std::min(s, std::sqrt((double)max_bytes / ((double)count * cw * ch * 4)));
	pic.w = std::max(1, (int)std::lround(cw * s));
	pic.h = std::max(1, (int)std::lround(ch * s));

	if (count == 1) {
		std::vector<uint8_t> px;
		if (!copy_scaled(f, first.p, pic.w, pic.h, px)) {
			pic.error = "Windows can't read this picture";
			return pic;
		}
		pic.frames.push_back(std::move(px));
		pic.delays.push_back(1.0);
		return pic;
	}

	// An animated GIF: each frame drawn onto the canvas (frames are often only the part that
	// changed), then the canvas copied (and shrunk). Disposal: 2 clears the frame's area to
	// transparent afterwards, 3 puts back what was there before it.
	std::vector<uint8_t> canvas((size_t)cw * ch * 4, 0), before;
	for (UINT i = 0; i < count; i++) {
		if (stop && *stop) {
			pic.error = "stopped";
			return pic;
		}
		Com<IWICBitmapFrameDecode> fr;
		if (FAILED(dec->GetFrame(i, fr.put())))
			break;
		Com<IWICMetadataQueryReader> m;
		fr->GetMetadataQueryReader(m.put());
		unsigned left = meta_uint(m.p, L"/imgdesc/Left", 0), top = meta_uint(m.p, L"/imgdesc/Top", 0);
		unsigned delay = meta_uint(m.p, L"/grctlext/Delay", 10); // in 1/100 s
		unsigned disposal = meta_uint(m.p, L"/grctlext/Disposal", 0);
		UINT fw = 0, fh = 0;
		fr->GetSize(&fw, &fh);
		std::vector<uint8_t> px;
		if (!copy_scaled(f, fr.p, (int)fw, (int)fh, px))
			break;
		if (disposal == 3)
			before = canvas;
		for (UINT y = 0; y < fh && top + y < ch; y++)
			for (UINT x = 0; x < fw && left + x < cw; x++) {
				const uint8_t *sp = &px[((size_t)y * fw + x) * 4];
				if (sp[3] == 0)
					continue; // (a GIF's transparent pixels let the canvas show)
				memcpy(&canvas[((size_t)(top + y) * cw + left + x) * 4], sp, 4);
			}
		std::vector<uint8_t> out;
		if ((int)cw == pic.w && (int)ch == pic.h) {
			out = canvas;
		} else {
			Com<IWICBitmap> bmp;
			if (FAILED(f->CreateBitmapFromMemory(cw, ch, GUID_WICPixelFormat32bppPBGRA, cw * 4,
							     (UINT)canvas.size(), canvas.data(), bmp.put())) ||
			    !copy_scaled(f, bmp.p, pic.w, pic.h, out))
				break;
		}
		pic.frames.push_back(std::move(out));
		pic.delays.push_back(delay <= 1 ? 0.1 : delay / 100.0); // (as browsers do: 0 or 1 means 0.1 s)
		if (disposal == 2 && left < cw) {
			size_t row = (size_t)std::min(fw, cw - left) * 4;
			for (UINT y = 0; y < fh && top + y < ch; y++)
				memset(&canvas[((size_t)(top + y) * cw + left) * 4], 0, row);
		} else if (disposal == 3 && !before.empty()) {
			canvas.swap(before);
		}
	}
	if (pic.frames.empty())
		pic.error = "Windows can't read this GIF";
	return pic;
}

} // namespace

Picture decode_picture(const std::string &path, const std::atomic<bool> *stop, int max_side, size_t max_bytes)
{
	HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	Picture pic;
	try {
		Com<IWICImagingFactory> f;
		if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
					    IID_PPV_ARGS(f.put()))))
			pic.error = "Windows' picture decoder isn't available";
		else
			pic = decode(f.p, path, stop, max_side, max_bytes);
	} catch (const std::bad_alloc &) {
		pic = Picture();
		pic.error = "not enough memory for this picture";
		pic.too_big = true;
	} catch (...) {
		pic = Picture();
		pic.error = "couldn't read this picture";
	}
	if (SUCCEEDED(co))
		CoUninitialize();
	return pic;
}

} // namespace mapcover
