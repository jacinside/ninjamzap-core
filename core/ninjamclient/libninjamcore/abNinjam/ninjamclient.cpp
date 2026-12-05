#include "./include/ninjamclient.h"
#include "./include/fileutil.h"
#include "./include/licensedialog.h"
#include "./include/stringutil.h"
#include "./include/remotechannel.h"
#include <sstream>
#include <condition_variable>

using namespace AbNinjam::Common;
using namespace std;

static int agree = 1;
static bool autoAgree = false;
static int bpm = 110;

// Bridge license callback — set by NinjamClientBridge to route to Swift
static int32_t (*g_bridgeLicenseCallback)(const char* text) = nullptr;

// License agreement synchronization (blocks C++ network thread while UI shows dialog)
static std::mutex g_license_mutex;
static std::condition_variable g_license_cv;
static bool g_license_pending = false;
static int g_license_result = 0;

extern "C" void NinjamClient_setBridgeLicenseCallback(int32_t (*cb)(const char*)) {
  g_bridgeLicenseCallback = cb;
}

int licensecallback(void *userData, const char *licensetext) {
  L_(ltrace) << "Entering licensecallback";

  if (!licensetext || !*licensetext) return 1; // No license text = accept

  // Prepare for blocking
  {
    std::lock_guard<std::mutex> lock(g_license_mutex);
    g_license_pending = true;
    g_license_result = 0;
  }

  // Notify UI to show dialog (fire-and-forget)
  if (g_bridgeLicenseCallback) {
    g_bridgeLicenseCallback(licensetext);
  }

  // Block this thread waiting for user response (120s timeout)
  {
    std::unique_lock<std::mutex> lock(g_license_mutex);
    bool responded = g_license_cv.wait_for(lock, std::chrono::seconds(120), [] {
      return !g_license_pending;
    });
    if (!responded) {
      L_(lwarning) << "License dialog timed out — rejecting";
      agree = 256;
      return 0;
    }
  }

  L_(ldebug) << "License response: " << (g_license_result ? "accepted" : "rejected");
  if (!g_license_result) {
    agree = 256;
  }
  return g_license_result;
}

// Called from Swift when user accepts/rejects the license
extern "C" void NinjamClient_respondToLicense(int accepted) {
  {
    std::lock_guard<std::mutex> lock(g_license_mutex);
    g_license_result = accepted ? 1 : 0;
    g_license_pending = false;
  }
  g_license_cv.notify_one();
}

// Cancel any pending license prompt (called during disconnect/cleanup)
extern "C" void NinjamClient_cancelPendingLicense() {
  {
    std::lock_guard<std::mutex> lock(g_license_mutex);
    if (!g_license_pending) return;
    g_license_result = 0;
    g_license_pending = false;
  }
  g_license_cv.notify_one();
}

void chatmsg_cb(void *userData, NJClient *inst, const char **parms,
                int nparms) {
  L_(ltrace) << "Entering chatmsg_cb";

  if (parms[2] && !strcmp(parms[2], "No BPM/BPI permission")) {
    L_(ldebug) << parms[2];
    string message = "!vote bpm ";
    message.append(to_string(bpm));
    inst->ChatMessage_Send("MSG", message.c_str());
  }
}

NinjamClient::NinjamClient() {
  L_(ltrace) << "[NinjamClient] Entering NinjamClient::NinjamClient";
  njClient->config_savelocalaudio = -1;
  njClient->LicenseAgreementCallback = licensecallback;
  njClient->ChatMessage_Callback = chatmsg_cb;
//  njClient->SetLocalChannelInfo(0, "channel0", true, 0, false, 0, true, true);
//  njClient->SetLocalChannelMonitoring(0, false, 0.0f, false, 0.0f, false, false,
//                                      false, false);
  connectionThread = nullptr;
  stopConnectionThread = true;
}

NinjamClient::~NinjamClient() {
  L_(ltrace) << "[NinjamClient] Entering NinjamClient::~NinjamClient";
  disconnect();
  // Owned since construction (ninjamclient.h): without this every NinjamClient leaked its
  // NJClient — a process that creates one per session (the stream bot) grew per session.
  delete njClient;
  njClient = nullptr;
}

void keepConnectionThread(NinjamClient *ninjamClient) {
  L_(ltrace) << "Entering keepConnectionThread";

  // stopConnectionThread is reset by connect() before this thread starts: resetting it here
  // could undo a disconnect() that came first, and join() there would wait forever.
  NJClient *g_client = ninjamClient->gsNjClient();
  bool connected = false;
  while (g_client->GetStatus() >= 0 &&
         ninjamClient->gsStopConnectionThread() == false) {
    // Lock only around Run() — must release before sleeping so other threads
    // (audio, process timer) can acquire the mutex. Matches iOS pattern.
    bool didWork;
    {
      std::lock_guard<std::mutex> lock(ninjamClient->gsMtx());
      didWork = g_client->Run();
    }
    if (didWork) {
      // Sleep to prevent 100% CPU usage
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
#ifdef unix
      struct timespec ts = {0, 1000 * 1000};
      nanosleep(&ts, nullptr);
#elif defined(_WIN32)
      HANDLE hTimer = NULL;
      LARGE_INTEGER liDueTime;

      liDueTime.QuadPart = -10000LL;
      // Create an unnamed waitable timer.
      hTimer = CreateWaitableTimer(NULL, TRUE, NULL);
      if (NULL == hTimer) {
        L_(ltrace) << "CreateWaitableTimer failed";
      } else {
        // Set a timer to wait for 1 ms.
        if (!SetWaitableTimer(hTimer, &liDueTime, 0, NULL, NULL, 0)) {
          L_(ltrace) << "SetWaitableTimer failed";
        } else {
          if (WaitForSingleObject(hTimer, INFINITE) != WAIT_OBJECT_0) {
            L_(ltrace) << "WaitForSingleObject failed";
          } else {
            L_(ltrace) << "Timer was signaled.";
          }
        }
      }
#endif

      if (g_client->GetStatus() == 0) {
        if (!connected) {
          L_(ldebug) << "status: " << g_client->GetStatus();
          L_(ldebug) << "bpi: " << g_client->GetBPI();
          L_(ldebug) << "bpm: " << g_client->GetActualBPM();
          L_(ldebug) << "is audio running: " << g_client->IsAudioRunning();
          L_(ldebug) << "user: " << g_client->GetUser();
          L_(ldebug) << "hostname: " << g_client->GetHostName();
          L_(ldebug) << "num users: " << g_client->GetNumUsers() << endl;
        }
        connected = true;
      }
    }
  }
}

NinjamClientStatus
NinjamClient::connect(ConnectionProperties *connectionProperties) {
  L_(ltrace) << "[NinjamClient] Entering NinjamClient::connect";
  path propertiesPath = getHomePath();
  ostringstream oss;
  oss << "abNinjam" << separator() << "connection.properties";
  propertiesPath /= oss.str();
  if (exists(propertiesPath)) {
    L_(ldebug) << "Configuration file provided: " << propertiesPath;
    connectionProperties->readFromFile(propertiesPath);
  } else {
    L_(ldebug) << "[NinjamClient] Configuration file not provided.";
  }

  if (isEmpty(connectionProperties->gsHost())) {
    return serverNotProvided;
  }

  if (isEmpty(connectionProperties->gsUsername())) {
    connectionProperties->gsUsername() = strdup("anonymous");
  } else {
    const char *anonPrefix = "anonymous:";
    if (isEmpty(connectionProperties->gsPassword())
        && strncmp(connectionProperties->gsUsername(), anonPrefix, strlen(anonPrefix)) != 0) {
      string anonUser = string(anonPrefix);
      anonUser.append(connectionProperties->gsUsername());
      connectionProperties->gsUsername() = strdup(anonUser.c_str());
    }
  }

  // A previous connection that dropped by itself (no disconnect()): its thread has left its
  // loop but is still to be joined, and `connected` still says yes, so the result below would
  // be that connection's, not this attempt's (a reconnect reported "ok" without a server).
  stopConnectionThread = true;
  if (connectionThread) {
    if (connectionThread->joinable()) connectionThread->join();
    delete connectionThread;
    connectionThread = nullptr;
  }
  connected = false;

  agree = 1;
  autoAgree = connectionProperties->gsAutoLicenseAgree();
  autoRemoteVolume = connectionProperties->gsAutoRemoteVolume();

  L_(ltrace) << "[NinjamClient] Status: " << njClient->GetStatus();
  L_(ltrace) << "[NinjamClient] IsAudioRunning: " << njClient->IsAudioRunning();

  // TODO: check if "if" condition is needed here
  if (njClient->GetStatus() != 0 && njClient->IsAudioRunning() != 1) {
    njClient->Connect(connectionProperties->gsHost(),
                      connectionProperties->gsUsername(),
                      connectionProperties->gsPassword());
  }

  while (njClient->GetStatus() >= 0) {
    if (njClient->Run()) {
      if (njClient->GetStatus() == 0) {
        L_(ldebug) << "Connected";
        connected = true;
        break;
      }
    }
  }
  if (connected) {
    // Joined by disconnect(), so Disconnect() never runs while this thread is in Run().
    stopConnectionThread = false;
    connectionThread = new thread(keepConnectionThread, this);
    return ok;
  }
  if (agree == 256) {
    L_(lwarning) << "[NinjamClient] License not accepted. Not Connected.";
    return licenseNotAccepted;
  }
  L_(lerror) << "[NinjamClient] Connection error";
  return connectionError;
}

void NinjamClient::disconnect() {
  L_(ltrace) << "[NinjamClient] Entering NinjamClient::disconnect";
  NinjamClient_cancelPendingLicense(); // Unblock license dialog if waiting
  stopConnectionThread = true;
  if (connectionThread) {
    // Wait for its last Run() (it leaves the loop at the next check of the flag).
    if (connectionThread->joinable()) connectionThread->join();
    delete connectionThread;
    connectionThread = nullptr;
  }
  if (connected && njClient) {
      njClient->Disconnect();
  }
  connected = false;
}

void NinjamClient::audiostreamOnSamples(float **inbuf, int innch,
                                        float **outbuf, int outnch, int len,
                                        int srate) {
  L_(ldebug) << "[NinjamClient] Entering NinjamClient::audiostreamOnSamples with frame rate: "
              << srate;
  if (!connected) {
    // clear all output buffers
    clearBuffers(outbuf, outnch, len);
  }
  if (connected) {
    njClient->AudioProc(inbuf, innch, outbuf, outnch, len, srate);
  }
//  bool hasOutput = false;
//  for (int i = 0; i < len * outnch; ++i) {
//      if (std::fabs(outbuf[i]) > 0.001f) {
//          hasOutput = true;
//          break;
//      }
//  }
//  if (hasOutput) {
//      std::cout << "🔊 Audio remoto mezclado OK en outBuffer!" << std::endl;
//  } else {
//      std::cout << "🛑 outBuffer está en silencio" << std::endl;
//  }
}

void NinjamClient::audiostreamForSync(float **inbuf, int innch, float **outbuf,
                                      int outnch, int len, int srate) {
  L_(ltrace) << "[NinjamClient] Entering NinjamClient::audiostreamForSync";
  clearBuffers(outbuf, outnch, len);
  if (connected) {
    clearBuffers(inbuf, innch, len);
    njClient->AudioProc(inbuf, innch, outbuf, outnch, len, srate);
    clearBuffers(outbuf, outnch, len);
    clearBuffers(inbuf, innch, len);
  }
}

void NinjamClient::clearBuffers(float **buf, int nch, int len) {
  // L_(ltrace) << "[NinjamClient] Entering NinjamClient::clearBuffers";
  int x;
  for (x = 0; x < nch; x++)
    memset(buf[x], 0, sizeof(float) * static_cast<unsigned long>(len));
  return;
}

void NinjamClient::adjustVolume() {
  L_(ltrace) << "[NinjamClient] Entering NinjamClient::adjustVolume";
  if (autoRemoteVolume) {
    int totalRemoteChannels = 0;
    float adjustedVolume = 1.f;
    int mostUserChannels = 0;
    int numUsers = njClient->GetNumUsers();
    L_(ldebug) << "[NinjamClient] numUsers: " << numUsers;
    if (numUsers < ADJUST_VOLUME) {
      for (int useridx = 0; useridx < numUsers; useridx++) {
        for (int channelidx = 0; channelidx < MAX_USER_CHANNELS; channelidx++) {
          if (njClient->EnumUserChannels(useridx, channelidx) > -1) {
            totalRemoteChannels++;
            if (channelidx > mostUserChannels) {
              mostUserChannels = channelidx;
            }
          } else {
            break;
          }
        }
      }
      L_(ldebug) << "[PlugProcessor] totalRemoteChannels: "
                 << totalRemoteChannels;
      if (totalRemoteChannels > 0) {
        adjustedVolume = adjustedVolume / totalRemoteChannels;
        L_(ldebug) << "[PlugProcessor] adjustedVolume: " << adjustedVolume;
        for (int useridx = 0; useridx < numUsers; useridx++) {
          for (int channelidx = 0; channelidx <= mostUserChannels;
               channelidx++) {
            setUserChannelVolume(useridx, channelidx, adjustedVolume);
          }
          L_(ltrace) << "[PlugProcessor] Channels volume updated for useridx: "
                     << useridx;
        }
      }
    }
  }
}

std::vector<AbNinjam::Common::RemoteUser> NinjamClient::getRemoteUsers() {
  L_(ltrace) << "[NinjamClient] Entering NinjamClient::getRemoteUsers";
  std::vector<RemoteUser> users;
  int numUsers = njClient->GetNumUsers();
  L_(ltrace) << "[NinjamClient] numUsers: " << numUsers;
  for (int useridx = 0; useridx < numUsers; useridx++) {
    // By value: these were new'd and pushed by copy but never deleted — a leak on every
    // call. getRemoteUsers runs every ~500 ms in the always-on bot (AssignStemOutputs), so
    // it leaked a RemoteUser + one RemoteChannel per channel each tick.
    RemoteUser user;
    user.id = useridx;
    user.name = njClient->GetUserState(useridx);
    L_(ltrace) << "[NinjamClient] user.id: " << user.id;
    L_(ltrace) << "[NinjamClient] user.name: " << user.name;
    for (int channelidx = 0; channelidx < MAX_USER_CHANNELS; channelidx++) {
      float vol;
      int flags = 0;
      int outIndex = -1;
      char *result =
      njClient->GetUserChannelState(useridx, channelidx, nullptr, &vol, nullptr, nullptr, nullptr, &outIndex, &flags);
      if (result != 0) {
        // Detect stereo from the actual decoded Vorbis stream channel count
        // Returns 0 if decoder not yet active, 1 for mono, 2 for stereo
        int decodedNch = njClient->GetUserChannelDecodedNch(useridx, channelidx);
        bool isStereo = (decodedNch >= 2);

        RemoteChannel channel;
        channel.id = channelidx;
        channel.volume = vol;
        channel.name = result;
        channel.isStereo = isStereo;
        channel.channelPairIndex = -1;
        channel.flags = flags;
        user.channels.push_back(channel);
        L_(ltrace) << "[NinjamClient] channel.id: " << channel.id;
        L_(ltrace) << "[NinjamClient] channel.volume: " << channel.volume;
        L_(ltrace) << "[NinjamClient] channel.name: " << channel.name;
      } else {
        L_(ltrace) << "[NinjamClient] No channel with id " << channelidx
                   << " found for user " << user.name;
      }
    }
    users.push_back(std::move(user));
  }
  return users;
}

void NinjamClient::setBpm(int tempo) {
  L_(ltrace) << "[NinjamClient] Entering NinjamClient::setBpm";
  bpm = tempo;
  string message = "bpm ";
  message.append(to_string(tempo));
  njClient->ChatMessage_Send("ADMIN", message.c_str());
}

void NinjamClient::setUserChannelVolume(int userId, int channelId,
                                        float volume) {
  L_(ltrace) << "[NinjamClient] Entering NinjamClient::setUserChannelVolume";
  L_(ltrace) << "[NinjamClient] userId: " << userId;
  L_(ltrace) << "[NinjamClient] channelId: " << channelId;
  L_(ltrace) << "[NinjamClient] volume: " << volume;
  if (njClient) {
    njClient->SetUserChannelState(userId, channelId, false, false, true, volume,
                                  false, 0.f, false, false, false, false);
  }
}

void NinjamClient::setUserState(int userId, bool setvol, float vol, bool setpan, float pan, bool setmute, bool mute) {
  if (njClient) {
    njClient->SetUserState(userId, setvol, vol, setpan, pan, setmute, mute);
  }
}

//int useridx, int channelidx,bool setsub, bool sub, bool setvol, float vol, bool setpan, float pan, bool setmute, bool mute, bool setsolo, bool solo, bool setoutch, int outchannel)
void NinjamClient::setUserChannelState(int userId, int channelId,bool setsub, bool sub, bool setvol, float vol, bool setpan, float pan, bool setmute, bool mute, bool setsolo, bool solo, bool setoutch, int outchannel) {
  L_(ltrace) << "[NinjamClient] Entering NinjamClient::setUserChannelState";
  L_(ltrace) << "[NinjamClient] userId: " << userId;
  L_(ltrace) << "[NinjamClient] channelId: " << channelId;
  L_(ltrace) << "[NinjamClient] volume: " << vol;
  if (njClient) {
    njClient->SetUserChannelState(userId, channelId, setsub, sub, setvol, vol,
                                  setpan, pan, setmute, mute, setsolo, solo, setoutch, outchannel);
  }
}

void NinjamClient::setLocalChannelVolume(int channelId, float volume) {
  L_(ltrace) << "[NinjamClient] Entering NinjamClient::setLocalChannelVolume";
  L_(ltrace) << "[NinjamClient] channelId: " << channelId;
  L_(ltrace) << "[NinjamClient] volume: " << volume;
  if (njClient) {
    if (volume > 1 || volume < 0) {
      L_(lwarning) << "[NinjamClient] monitor volume is out of range";
    } else {
      njClient->SetLocalChannelMonitoring(channelId, true, volume, false, 0.0f,
                                          false, false, false, false);
    }
  }
}


void NinjamClient::sendChatMessage(std::string message) {
  L_(ltrace) << "[NinjamClient] Entering NinjamClient::sendChatMessage";
  if (njClient) {
    njClient->ChatMessage_Send("MSG", message.c_str());
  }
}

void NinjamClient::sendPrivateMessage(const std::string &toUser, const std::string &message) {
  if (njClient && !toUser.empty() && !message.empty()) {
    njClient->ChatMessage_Send("PRIVMSG", toUser.c_str(), message.c_str());
  }
}

void NinjamClient::setRawDataCallback(NJClient::RawDataCallback cb, void *userData) {
  if (njClient) {
    njClient->RawData_Callback = cb;
    njClient->RawData_User = userData;
  }
}

void NinjamClient::rawDataSendBegin(unsigned char outGuid[16], unsigned int fourcc, int chidx, int estsize) {
  if (njClient) {
    njClient->RawDataSendBegin(outGuid, fourcc, chidx, estsize);
  }
}

void NinjamClient::rawDataSendWrite(const unsigned char guid[16], const void *data, int dataLen, bool isEnd) {
  if (njClient) {
    njClient->RawDataSendWrite(guid, data, dataLen, isEnd);
  }
}
