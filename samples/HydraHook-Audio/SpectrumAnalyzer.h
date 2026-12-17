#pragma once

#include "AudioDsp.h"
#include <complex>
#include <numbers>

namespace audio
{
	class SpectrumAnalyzer
	{
		using Complex = std::complex<float>;
		std::array<Complex, 2048> bins_{};

		void Transform(size_t n) noexcept
		{
			for (size_t i = 1, j = 0; i < n; ++i)
			{
				size_t bit = n / 2;
				while (j & bit)
				{
					j ^= bit;
					bit >>= 1;
				}
				j ^= bit;
				if (i < j)
					std::swap(bins_[i], bins_[j]);
			}
			for (size_t len = 2; len <= n; len *= 2)
			{
				const auto step = std::polar(1.f, -2.f * std::numbers::pi_v<float> / static_cast<float>(len));
				for (size_t base = 0; base < n; base += len)
				{
					Complex phase{1.f};
					for (size_t j = base; j < base + len / 2; ++j)
					{
						const auto odd = phase * bins_[j + len / 2];
						bins_[j + len / 2] = bins_[j] - odd;
						bins_[j] += odd;
						phase *= step;
					}
				}
			}
		}

	public:
		static constexpr size_t Bands = 48;
		std::array<float, Bands> level{}, hold{};

		void Analyze(std::span<const Stereo> samples, uint32_t rate, float seconds) noexcept
		{
			const auto n = samples.size();
			if (!rate || (n != 512 && n != 1024 && n != 2048))
				return;
			const auto length = static_cast<float>(n);
			for (size_t i = 0; i < n; ++i)
			{
				const float phase = 2.f * std::numbers::pi_v<float> * static_cast<float>(i) / length;
				const float hann = .5f - .5f * std::cos(phase);
				bins_[i] = Complex(samples[i].left, samples[i].right) * hann;
			}
			Transform(n);

			std::array<float, Bands> target{};
			for (size_t i = 1; i < n / 2; ++i)
			{
				const float hz = static_cast<float>(i) * rate / length;
				if (hz < 20.f || hz > 20000.f)
					continue;
				const auto band = (std::min)(Bands - 1, static_cast<size_t>(Bands * std::log10(hz / 20.f) / 3.f));
				// Packing L+iR into one FFT preserves out-of-phase stereo.
				// Combine mirror-bin power and compensate Hann coherent gain.
				const float amplitude = 2.f * std::sqrt(std::norm(bins_[i]) + std::norm(bins_[n - i])) / length;
				target[band] = (std::max)(target[band], amplitude);
			}
			const float attack = 1.f - std::exp(-seconds / .025f);
			const float release = 1.f - std::exp(-seconds / .22f);
			const float decay = std::exp(-seconds / .85f);
			for (size_t i = 0; i < Bands; ++i)
			{
				level[i] += (target[i] - level[i]) * (target[i] > level[i] ? attack : release);
				hold[i] = (std::max)(hold[i] * decay, level[i]);
			}
		}
	};
}
