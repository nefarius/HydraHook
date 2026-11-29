#include "ImageFile.h"

#include <cctype>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#endif

namespace locksmith::lab
{
	namespace
	{
		Image AllocateImage(unsigned width, unsigned height)
		{
			if (width != vision::CalibratedWidth || height != vision::CalibratedHeight)
				throw std::runtime_error("expected a full 1920x1080 rendered frame");
			return {width, height, std::vector<std::uint8_t>(width * height * 3u)};
		}

		Image LoadPpm(const std::filesystem::path& path)
		{
			std::ifstream input(path, std::ios::binary);
			if (!input)
				throw std::runtime_error("could not open image file");

			const auto skipComments = [&]
			{
				while ((input >> std::ws).peek() == '#')
					input.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
			};

			std::string magic;
			unsigned width = 0;
			unsigned height = 0;
			unsigned maxValue = 0;
			input >> magic;
			skipComments();
			input >> width;
			skipComments();
			input >> height;
			skipComments();
			input >> maxValue;
			const int separator = input.get();
			if (magic != "P6" || maxValue != 255 || separator == std::char_traits<char>::eof() ||
				!std::isspace(separator))
				throw std::runtime_error("expected an 8-bit binary RGB PPM");
			if (separator == '\r' && input.peek() == '\n')
				input.get();

			auto image = AllocateImage(width, height);
			if (!input.read(reinterpret_cast<char*>(image.rgb.data()), static_cast<std::streamsize>(image.rgb.size())))
				throw std::runtime_error("truncated PPM pixel data");
			return image;
		}

#ifdef _WIN32
		struct ComSession
		{
			ComSession()
			{
				if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)))
					throw std::runtime_error("could not initialize Windows imaging");
			}

			~ComSession()
			{
				CoUninitialize();
			}
		};

		Image LoadWithWic(const std::filesystem::path& path)
		{
			using Microsoft::WRL::ComPtr;
			const ComSession session;

			ComPtr<IWICImagingFactory> factory;
			ComPtr<IWICBitmapDecoder> decoder;
			ComPtr<IWICBitmapFrameDecode> frame;
			if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
					IID_PPV_ARGS(&factory))) ||
				FAILED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
					WICDecodeMetadataCacheOnDemand, &decoder)) ||
				FAILED(decoder->GetFrame(0, &frame)))
				throw std::runtime_error("could not decode image file");

			UINT width = 0;
			UINT height = 0;
			if (FAILED(frame->GetSize(&width, &height)))
				throw std::runtime_error("could not read image dimensions");

			auto image = AllocateImage(width, height);
			ComPtr<IWICFormatConverter> converter;
			if (FAILED(factory->CreateFormatConverter(&converter)) ||
				FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat24bppRGB,
					WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) ||
				FAILED(converter->CopyPixels(nullptr, width * 3u,
					static_cast<UINT>(image.rgb.size()), image.rgb.data())))
				throw std::runtime_error("could not convert screenshot to RGB");
			return image;
		}
#endif
	}

	Image ReadRgbImage(const std::filesystem::path& path)
	{
		if (path.extension() == ".ppm" || path.extension() == ".PPM")
			return LoadPpm(path);

#ifdef _WIN32
		return LoadWithWic(path);
#else
		throw std::runtime_error("this build reads binary PPM screenshots");
#endif
	}
}
