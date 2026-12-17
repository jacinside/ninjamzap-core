// ninjamclientAdapter.h
#ifndef NINJAMCLIENTADAPTER_H
#define NINJAMCLIENTADAPTER_H

#include "include/ninjamclient.h"
#include "include/remoteuser.h"

#ifdef __cplusplus
#include <string>
#include <functional>
#include <vector>
#include <map>
#include <cmath>
#include <mutex>
#endif

// Simple sine wave generator for metronome sounds
struct MetronomeSound {
    static const int SAMPLE_RATE = 48000;
    static const int TICK_DURATION_MS = 50;
    static const int SAMPLES = (SAMPLE_RATE * TICK_DURATION_MS) / 1000;
  
    float downbeatSamples[SAMPLES];
    float regularSamples[SAMPLES];
    bool initialized = false;
    
    void initialize() {
        if (initialized) return;
        
        // Generate a higher frequency sine wave for downbeat (1000Hz)
        for (int i = 0; i < SAMPLES; i++) {
            float phase = static_cast<float>(i) / SAMPLE_RATE;
            float amplitude = 1.0f - (static_cast<float>(i) / SAMPLES); // Simple fade out
            downbeatSamples[i] = amplitude * std::sin(2.0f * M_PI * 1000.0f * phase);
        }
        
        // Generate a lower frequency sine wave for regular beats (800Hz)
        for (int i = 0; i < SAMPLES; i++) {
            float phase = static_cast<float>(i) / SAMPLE_RATE;
            float amplitude = 0.8f - (static_cast<float>(i) / SAMPLES); // Quieter & fade out
            regularSamples[i] = amplitude * std::sin(2.0f * M_PI * 800.0f * phase);
        }
        
        initialized = true;
    }
    
    const float* getSamples(bool isDownbeat) const {
        return isDownbeat ? downbeatSamples : regularSamples;
    }
    
    int getSampleCount() const {
        return SAMPLES;
    }
};


// Callback type definitions
using OnConnectCallback = std::function<void()>;
using OnDisconnectCallback = std::function<void(int reason)>;
using OnChatMessageCallback = std::function<void(const char* username, const char* message)>;
// A private message (PRIVMSG) to this user only. Unset: it goes to OnChatMessageCallback as before.
using OnPrivateMessageCallback = std::function<void(const char* fromUser, const char* message)>;
using OnIntervalCallback = std::function<void(int bpm, int bpi)>;
using OnRawDataCallback = std::function<void(int eventType, const unsigned char *guid,
                                              unsigned int fourcc, const char *username,
                                              int chidx, const void *data, int dataLen)>;

class NinjamClientAdapter {
public:
    NinjamClientAdapter();
    ~NinjamClientAdapter();
    
    // Connection management
    void setCredentials(const std::string& username, const std::string& password);
    void connect(const std::string& host, int port);
    void disconnect();
    bool isConnected() const;
    // Largest send backlog since the last call (NJClient::TakeSendBacklogMax).
    void takeSendBacklogMax(int *bytes, int *messages);
    // Per remote user ("name@ip"): audio played as silence since the last call because it
    // arrived late (NJClient::TakeUserLateMs), in ms.
    std::vector<std::pair<std::string, double>> takeLateAudio();
    // Tests only: the NJClient underneath (tests/video-sync drives it directly).
    NJClient *njClientForTest() { return client->gsNjClient(); }
    void process();
    
    // Audio configuration and processing
    void setAudioConfig(int sampleRate, int channels);
    void processAudio(float* inBufferLeft,float* inBufferRight,float* outBufferLeft,float* outBufferRight,int numFrames);
//    void processAudio(float* inBuffer, float* outBuffer, int numFrames);
    void sendAudio(const float* data, int size, int channelIndex, bool forSync = false);
    
    // Callbacks
    void setOnConnect(OnConnectCallback callback);
    void setOnDisconnect(OnDisconnectCallback callback);
    void setOnChatMessage(OnChatMessageCallback callback);
    void setOnPrivateMessage(OnPrivateMessageCallback callback) { onPrivateMessageCallback = std::move(callback); }
    void setOnInterval(OnIntervalCallback callback);
    void setOnRawData(OnRawDataCallback callback);
    void setIntervalSwapCallback(std::function<void()> callback);
    void setVideoFrameReadyCallback(NJClient::VideoFrameReadyCallback callback);

    // Raw data send
    void rawDataSendBegin(unsigned char outGuid[16], unsigned int fourcc, int chidx, int estsize);
    void rawDataSendWrite(const unsigned char guid[16], const void *data, int dataLen, bool isEnd);

    // Video channel management (delegates to NJClient)
    void setVideoChannel(int chidx, unsigned int fourcc);
    void stopVideoChannel();
    void queueVideoFrame(const void *data, int len);
    void setVideoSPSPPS(const void *data, int len);
    void resetVideoSync();
  
    // Channel management
    void removeLocalChannel(int channelIndex);
    void setLocalChannelMonitoring(int index, float volume, float pan, bool mute, bool solo);
    void setLocalChannelSendGain(int index, float gain);
    void SetLocalChannelInfo(int index, const char* name, bool setsrcch, int srcch, bool setxmit, bool xmit, bool setflags, int flags);
    // Vorbis encoder bitrate for the local channel. NJClient maps bitrate → qv
    // internally (njclient.cpp:74-97). Triggers encoder rebuild on next process_samples
    // when bitrate differs from the active encoder (njclient.cpp:1978).
    void setLocalChannelBitrate(int index, int bitrate);
    void subscribeToAllRemoteChannels();
    void getOutputPeaks(float* left, float* right);
  
    // User management
    void sendUserMask(unsigned int mask);
    
    // Metronome control
    void setMetronome(float volume, bool mute, float pan);
    // Routes the metronome to a specific output channel pair. `chidx & 0xff` is
    // the output channel index, `chidx | 1024` flags mono mode (write only to
    // that single channel, not chidx+1). This lets the host (e.g. iOS engine)
    // split metronome from the music mix so recording can omit it without
    // adding any audio processing — the metronome lives in its own output
    // channel rendered by NJClient in the same audio pass as everything else.
    void setMetronomeChannel(int chidx);
    // Like processAudio() but renders the metronome separately into a third
    // mono output buffer. Caller (e.g. iOS engine) mixes outBufferMetro into
    // its speaker bus but NOT into the recording bus, yielding a metronome-
    // free recording without any post-processing. Requires
    // setMetronomeChannel(2 | 1024) so NJClient writes the metronome to
    // outbuf[2] in mono mode.
    void processAudio3(
        float* inBufferLeft,
        float* inBufferRight,
        float* outBufferLeft,
        float* outBufferRight,
        float* outBufferMetro,
        int numFrames);

    // Like processAudio3() but accepts N deinterleaved hardware input
    // channels instead of a fixed stereo pair. All N channels are forwarded
    // to NJClient::AudioProc as innch; each local channel then selects which
    // of them it encodes via the srcch index set through SetLocalChannelInfo.
    // This is what enables multiple local channels sourced from different
    // physical inputs (e.g. ch 1+2 and ch 3+4 of a USB interface). Output
    // stays stereo music + mono metronome, exactly like processAudio3().
    void processAudioN(
        float** inChannels,
        int innch,
        float* outBufferLeft,
        float* outBufferRight,
        float* outBufferMetro,
        int numFrames);

    // N inputs → N outputs. Like processAudioN() but the output is a set of
    // `outnch` deinterleaved channels instead of fixed stereo + metronome, so
    // remote channels (SetUserChannelState setoutch), local monitors
    // (SetLocalChannelInfo setoutch) and the metronome (setMetronomeChannel)
    // land on whichever output channel/pair they are routed to. The caller
    // decides the layout, e.g. hardware outputs 0..H-1 plus the metronome on
    // its own channel H for click-free recording.
    void processAudioOutN(
        float** inChannels,
        int innch,
        float** outChannels,
        int outnch,
        int numFrames);

    // Max input / output channels processAudioN / processAudioOutN accept.
    static const int kMaxIOChannels = 64;

    // Local channels the server lets this user transmit (its `maxchan`, known
    // after the auth reply; NINJAM's default of 32 before that). Channels whose
    // index reaches it are silently not sent — hosts should cap new channels.
    int getMaxLocalChannels();

    // Output (0-based first channel) the local channels' monitor lands on —
    // the host's "master" output pair. Local channels have no per-channel
    // output route, so this offset is all they need (NJClient adds it to each
    // local channel's out index).
    void setLocalChannelOffset(int offset);

    // Session archive (the classic NINJAM / ReaNinjam session folder): from the
    // next interval on, every remote and local interval is kept as
    // <dir>/<0-f>/<guid>.ogg and indexed in <dir>/clipsort.log. `dir` must
    // exist. Returns false if an archive is already running.
    bool startSessionArchive(const char *dir, bool withVideo = false);
    // Stops saving and closes clipsort.log with its "end" line. Files of
    // intervals in progress complete normally.
    void stopSessionArchive();

    // Master volume controls
    void setMasterVolume(float volume, float pan, bool mute);
    
    // Chat functionality
    void sendChatMessage(const std::string& message);
    // To one user only (NINJAM PRIVMSG); the server doesn't echo it back to the sender.
    void sendPrivateMessage(const std::string& toUser, const std::string& message);
    
    // Session info
    int getBPM();
    int getBPI();
    double getIntervalPosition();
    void syncWithServerClock();
    
    // User and channel information
    std::vector<AbNinjam::Common::RemoteUser> getRemoteUsers();
    void setUserChannelVolume(int userId, int channelId, float volume);
    void setUserState(int userId, bool setvol, float vol, bool setpan, float pan, bool setmute, bool mute);
    void setUserChannelState(int userId, int channelId,bool setsub, bool sub, bool setvol, float vol, bool setpan, float pan, bool setmute, bool mute, bool setsolo, bool solo, bool setoutch, int outchannel);
    void setLocalChannelVolume(int channelId, float volume);
    float getUserChannelPeak(int useridx, int channelidx, int whichch);
    
    // Server information
    std::string getServerStatus();
    std::string getErrorString();
    const char* getLocalUserName();
    bool isServerVideoSupported();
    int getServerVideoMaxTier();

    // Metronome playback
    void playMetronomeTick(bool isDownbeat);
  
    // Invalidate the cache. Thread-safe: serialized with getCachedRemoteUsers
    // via usersCacheMutex so a connection-thread invalidation cannot race a
    // read in progress.
    void invalidateUsersCache() {
        std::lock_guard<std::mutex> lock(usersCacheMutex);
        usersCacheValid = false;
    }

    // Returns a copy of the cached remote users, refilling from the underlying
    // NjClient if invalidated. Called from multiple threads (UI bridge, audio
    // render callback in VU updates). The std::vector copy on return is not
    // safe to race against a concurrent move-assign in another thread — build
    // 130 crashed on iPhone 17 (iOS 26.5) inside malloc when the audio render
    // thread tried to copy the vector while another thread was refilling it.
    // The mutex briefly blocks the audio render thread; acceptable because
    // the vector is tiny (a handful of remote users) and writes are rare.
    std::vector<AbNinjam::Common::RemoteUser> getCachedRemoteUsers() {
        std::lock_guard<std::mutex> lock(usersCacheMutex);
        if (!usersCacheValid) {
            usersCache = client->getRemoteUsers();
            usersCacheValid = true;
        }
        return usersCache;
    }
  // Callbacks
  OnConnectCallback onConnectCallback;
  OnDisconnectCallback onDisconnectCallback;
  OnChatMessageCallback onChatMessageCallback;
  OnPrivateMessageCallback onPrivateMessageCallback;
  OnIntervalCallback onIntervalCallback;
  OnRawDataCallback onRawDataCallback;
  std::function<void()> intervalSwapCb;


private:
    int archivePrevSaveMode = -1;
    // Clock sync variables
    double lastSyncTime = 0.0;
    double intervalStartTime = 0.0;
    std::vector<double> clockDriftHistory = std::vector<double>(10, 0.0);
    int clockDriftIndex = 0;
    int numFrames = 0;
  
    // Interval callback
    int lastReportedBPM = -1;
    int lastReportedBPI = -1;
    double intervalCheckTimer = 0.0;
  
    // Caché para usuarios remotos
    std::vector<AbNinjam::Common::RemoteUser> usersCache;
    bool usersCacheValid = false;
    std::mutex usersCacheMutex;
    
  // Private helper methods
    void setupInitialState();

    // JS channel id -> contiguous NJClient channel_idx mapping.
    //
    // NJClient identifies local channels by channel_idx and REQUIRES them to be
    // contiguous 0..maxLocalCh-1 (see njclient.cpp: it normalizes channel_idx to
    // array order on connect, and process_samples skips any channel whose
    // channel_idx >= m_max_localch, which the server dictates via its auth reply).
    // The JS layer allocates non-contiguous channel ids (0, 4, ...), and passing
    // those straight through as channel_idx means a 2nd local channel added
    // mid-session lands on channel_idx=4 — rejected by servers with a low maxchan
    // (e.g. ninjammer): VU moves (source captured pre-NJClient) but no audio is
    // transmitted/heard. This map decouples the stable JS id from the contiguous
    // NJClient slot: SetLocalChannelInfo allocates the lowest free slot for a new
    // id; all other per-channel calls translate through it; remove frees the slot.
    std::map<int, int> localIdToNjIdx;
    // Resolve (or allocate, when createIfMissing) the NJClient channel_idx for a
    // JS channel id. Returns -1 if unknown and not creating.
    int njLocalIdx(int jsChannelId, bool createIfMissing);
    
    // Member variables
    AbNinjam::Common::NinjamClient* client;
    std::string username;
    std::string password;
    bool connected;
    
    // Audio settings
    int sampleRate;
    int numChannels;
    float** inputBuffer;
    float** outputBuffer;
    // Mono staging buffer for the metronome output channel when using
    // processAudio3(). Allocated alongside outputBuffer in the same path.
    float*  metroOutputBuffer;
    // Multi-channel input staging for processAudioN(). Holds up to
    // inputBufferNCount deinterleaved hardware input channels. Kept separate
    // from inputBuffer (which stays 2-channel for processAudio/processAudio3)
    // so the legacy paths are untouched. Allocated once in setAudioConfig().
    float** inputBufferN;
    int     inputBufferNCount;
    // Output staging for processAudioOutN() (kMaxIOChannels + 1 so a caller
    // can place the metronome after a full set of hardware outputs).
    float** outputBufferN;
    int     outputBufferNCount;
    
    // Metronome settings
    bool metronomeEnabled;
    float metronomeVolume;
    float metronomePan;
    
    // Master settings
    float masterVolume;
    float masterPan;
    bool masterMute;
    
    // Interval tracking
    double lastIntervalPosition;
    double getTimeInSeconds();
};

#endif // NINJAMCLIENTADAPTER_H
