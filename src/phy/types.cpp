#include "logger.hpp"
#include "phy/types.hpp"

std::mutex &fftw_mutex()
{
    static std::mutex mutex;
    return mutex;
}

FFTWPlan::FFTWPlan(int size, Direction direction)
    : size(size)
{
    if (size == 0 || size > std::numeric_limits<int>::max())
        logs::dsp.critical("Invalid FFT length");

    std::scoped_lock lock(fftw_mutex());

    in = static_cast<fftwf_complex *>(fftwf_malloc(sizeof(fftwf_complex) * size));
    out = static_cast<fftwf_complex *>(fftwf_malloc(sizeof(fftwf_complex) * size));

    if (!in || !out)
    {
        fftwf_free(in);
        fftwf_free(out);
        logs::dsp.critical("FFT plan allocation error");
    }

    int sign = (direction == Forward) ? FFTW_FORWARD : FFTW_BACKWARD;
    plan = fftwf_plan_dft_1d(static_cast<int>(size), in, out, sign, FFTW_MEASURE);

    if (!plan)
    {
        fftwf_free(in);
        fftwf_free(out);
        logs::dsp.critical("fftwf_plan_dft_1d failed");
    }
}

FFTWPlan::~FFTWPlan()
{
    std::scoped_lock lock(fftw_mutex());
    fftwf_destroy_plan(plan);
    fftwf_free(in);
    fftwf_free(out);
}

void FFTWPlan::clear()
{
    for (size_t i = 0; i < size; ++i)
    {
        in[i][0] = 0.0f;
        in[i][1] = 0.0f;
    }
}
