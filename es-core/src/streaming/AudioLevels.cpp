#include "streaming/AudioLevels.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "Log.h"
#include "Settings.h"

namespace
{
	const int RATE = 22050;
	const int N = 1024;		// FFT window : 46 ms
	const int HOP = 735;	// 30 analyses a second

	std::atomic<float> sLevels[AudioLevels::BANDS];
	std::atomic<bool>  sLive(false);
	std::atomic<long long> sLastRequest(0);
	std::atomic<bool>  sRunning(false);
	std::mutex         sMutex;

	long long nowMs()
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	void fft(std::vector<float>& re, std::vector<float>& im)
	{
		const int n = (int)re.size();
		for (int i = 1, j = 0; i < n; i++)
		{
			int bit = n >> 1;
			for (; j & bit; bit >>= 1)
				j ^= bit;
			j ^= bit;
			if (i < j)
			{
				std::swap(re[i], re[j]);
				std::swap(im[i], im[j]);
			}
		}
		for (int len = 2; len <= n; len <<= 1)
		{
			float ang = -2.0f * (float)M_PI / len;
			float wr = std::cos(ang), wi = std::sin(ang);
			for (int i = 0; i < n; i += len)
			{
				float cr = 1, ci = 0;
				for (int k = 0; k < len / 2; k++)
				{
					int a = i + k, b = i + k + len / 2;
					float tr = re[b] * cr - im[b] * ci;
					float ti = re[b] * ci + im[b] * cr;
					re[b] = re[a] - tr; im[b] = im[a] - ti;
					re[a] += tr; im[a] += ti;
					float ncr = cr * wr - ci * wi;
					ci = cr * wi + ci * wr;
					cr = ncr;
				}
			}
		}
	}

	// Analyses one window of samples into band levels, with a slow auto gain and a fast attack, slower release
	struct Analyser
	{
		std::vector<float> window, re, im;
		int lo[AudioLevels::BANDS], hi[AudioLevels::BANDS];
		float peak = 0.02f;
		float bandPeak[AudioLevels::BANDS] = { 0 };
		float smooth[AudioLevels::BANDS] = { 0 };

		Analyser() : window(N), re(N), im(N)
		{
			for (int i = 0; i < N; i++)
				window[i] = 0.5f - 0.5f * std::cos(2.0f * (float)M_PI * i / (N - 1));

			// log spaced bands from 50 Hz to 12 kHz
			float fLo = 50.0f, fHi = 12000.0f, binHz = (float)RATE / N;
			for (int b = 0; b < AudioLevels::BANDS; b++)
			{
				float a = fLo * std::pow(fHi / fLo, (float)b / AudioLevels::BANDS);
				float c = fLo * std::pow(fHi / fLo, (float)(b + 1) / AudioLevels::BANDS);
				lo[b] = std::max(1, (int)std::floor(a / binHz));
				hi[b] = std::max(lo[b], (int)std::ceil(c / binHz) - 1);
			}
		}

		void process(const int16_t* s)
		{
			for (int i = 0; i < N; i++)
			{
				re[i] = s[i] / 32768.0f * window[i];
				im[i] = 0;
			}
			fft(re, im);

			float raw[AudioLevels::BANDS];
			float maxRaw = 0;
			for (int b = 0; b < AudioLevels::BANDS; b++)
			{
				float sum = 0;
				for (int k = lo[b]; k <= hi[b]; k++)
					sum += std::sqrt(re[k] * re[k] + im[k] * im[k]);
				float v = sum / (hi[b] - lo[b] + 1);
				// a gentle tilt : high bands carry less energy
				v *= 1.0f + 0.35f * b;
				raw[b] = v;
				maxRaw = std::max(maxRaw, v);
			}

			// auto gain : follows the loudest band, falls slowly, never amplifies silence
			if (maxRaw > peak)
				peak = maxRaw;
			else
				peak = std::max(0.02f, peak * 0.995f);

			for (int b = 0; b < AudioLevels::BANDS; b++)
			{
				// each band also adapts to itself, so quiet highs still move (never below a third of the loudest band)
				bandPeak[b] = std::max(raw[b], bandPeak[b] * 0.99f);
				float v = raw[b] / std::max(bandPeak[b], peak * 0.33f);
				v = std::min(1.0f, std::max(0.0f, std::pow(v, 0.8f)));
				if (v > smooth[b])
					smooth[b] = smooth[b] * 0.3f + v * 0.7f;
				else
					smooth[b] = smooth[b] * 0.82f;
				sLevels[b] = smooth[b];
			}
		}
	};

	std::vector<std::vector<std::string>> commands()
	{
		std::vector<std::vector<std::string>> list;

		// espro.eq.capture : a command of your own that writes 22050 Hz, mono, signed 16 bit raw audio (or a wav) to stdout
		std::string custom = Settings::getInstance()->getString("espro.eq.capture");
		if (!custom.empty())
			list.push_back({ "/bin/sh", "-c", custom });

		list.push_back({ "parec", "-d", "@DEFAULT_MONITOR@", "--rate=22050", "--channels=1", "--format=s16le", "--latency-msec=30", "--raw" });
		list.push_back({ "pw-record", "-P", "stream.capture.sink=true", "--rate", "22050", "--channels", "1", "--format", "s16", "-" });
		list.push_back({ "pw-cat", "-r", "-P", "stream.capture.sink=true", "--rate", "22050", "--channels", "1", "--format", "s16", "-" });
		return list;
	}

	// Starts one capture command, returns its pid and the read end of its stdout, or -1
	pid_t spawn(const std::vector<std::string>& args, int& fdOut)
	{
		int fds[2];
		if (pipe(fds) != 0)
			return -1;

		pid_t pid = fork();
		if (pid < 0)
		{
			close(fds[0]);
			close(fds[1]);
			return -1;
		}

		if (pid == 0)
		{
			dup2(fds[1], 1);
			int nul = open("/dev/null", O_RDWR);
			if (nul >= 0)
			{
				dup2(nul, 0);
				dup2(nul, 2);
			}
			for (int fd = 3; fd < 256; fd++)
				close(fd);

			std::vector<char*> argv;
			for (auto& a : args)
				argv.push_back(const_cast<char*>(a.c_str()));
			argv.push_back(nullptr);
			execvp(argv[0], argv.data());
			_exit(127);
		}

		close(fds[1]);
		fdOut = fds[0];
		return pid;
	}

	void stop(pid_t pid, int fd)
	{
		if (fd >= 0)
			close(fd);
		if (pid > 0)
		{
			kill(pid, SIGTERM);
			int status;
			waitpid(pid, &status, 0);
		}
	}

	void run()
	{
		auto list = commands();
		size_t index = 0;
		int failures = 0;
		Analyser analyser;

		while (nowMs() - sLastRequest < 2000)
		{
			auto& args = list[index % list.size()];
			int fd = -1;
			pid_t pid = spawn(args, fd);
			bool gotData = false;

			if (pid > 0)
			{
				LOG(LogInfo) << "AudioLevels : capture with " << args[0];

				std::vector<int16_t> ring;
				std::vector<uint8_t> pending;
				bool headerChecked = false;
				long long lastData = nowMs();
				long long started = nowMs();

				while (nowMs() - sLastRequest < 2000)
				{
					struct pollfd p = { fd, POLLIN, 0 };
					int r = poll(&p, 1, 200);
					if (r > 0 && (p.revents & POLLIN))
					{
						uint8_t buf[4096];
						ssize_t n = read(fd, buf, sizeof(buf));
						if (n <= 0)
							break;

						pending.insert(pending.end(), buf, buf + n);
						lastData = nowMs();

						// pw-cat may write a wav header : skip it
						if (!headerChecked && pending.size() >= 44)
						{
							headerChecked = true;
							if (std::memcmp(pending.data(), "RIFF", 4) == 0)
								pending.erase(pending.begin(), pending.begin() + 44);
						}
						if (!headerChecked)
							continue;

						size_t samples = pending.size() / 2;
						size_t old = ring.size();
						ring.resize(old + samples);
						std::memcpy(ring.data() + old, pending.data(), samples * 2);
						pending.erase(pending.begin(), pending.begin() + samples * 2);

						while ((int)ring.size() >= N)
						{
							analyser.process(ring.data());
							ring.erase(ring.begin(), ring.begin() + HOP);
							gotData = true;
							sLive = true;
						}

						// never lag behind : drop old audio if the reader was slow
						if (ring.size() > (size_t)RATE)
							ring.erase(ring.begin(), ring.end() - N);
					}
					else if (r == 0 && nowMs() - lastData > 1500)
					{
						// no data for a while : the stream is gone (sink change, suspend)
						if (!gotData && nowMs() - started > 1500)
							break;
					}
					else if (r < 0 && errno != EINTR)
						break;
				}
			}

			stop(pid, fd);
			sLive = false;
			for (int b = 0; b < AudioLevels::BANDS; b++)
				sLevels[b] = 0;

			if (nowMs() - sLastRequest >= 2000)
				break;

			if (gotData)
				failures = 0;
			else
			{
				index++;
				failures++;
				if (failures == (int)list.size())
					LOG(LogWarning) << "AudioLevels : no capture command works (parec, pw-record), the equaliser animates on its own";
			}

			// don't spin when nothing works
			for (int i = 0; i < (failures >= (int)list.size() ? 50 : 5) && nowMs() - sLastRequest < 2000; i++)
				std::this_thread::sleep_for(std::chrono::milliseconds(200));
		}

		sRunning = false;
	}
}

void AudioLevels::request()
{
	sLastRequest = nowMs();

	std::lock_guard<std::mutex> lock(sMutex);
	if (sRunning)
		return;

	sRunning = true;
	std::thread(run).detach();
}

bool AudioLevels::isLive() { return sLive; }

float AudioLevels::get(int band)
{
	return band >= 0 && band < BANDS ? sLevels[band].load() : 0.0f;
}
