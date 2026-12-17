/*
    NINJAM - njclient.h
    Copyright (C) 2005 Cockos Incorporated

    NINJAM is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation; either version 2 of the License, or
    (at your option) any later version.

    NINJAM is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with NINJAM; if not, write to the Free Software
    Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
*/

/*

  This file defines the interface for the NJClient class, which handles 
  the bulk of logic and state of the client. 

  The basic premise of the NJClient class is, the UI code tells NJClient
  when the user tweaks something, and NJClient tells the UI code when
  it needs to update something.

  NJClient::Run() needs to be called regularly (preferably every 50ms or less).
  When calling, if Run() returns 0, you should immediately call it again. i.e.:

  while (!myClient->Run()); 

  Is how Run() should usually be called. In general it is easier to call Run() 
  from the UI thread in a timer, for example, but it turns out it's a lot better
  to call it from its own thread to ensure that some UI issue doesn't end up
  stalling it. If you go this route, you will want to put the Run() call inside
  of a mutex lock, and also any code that reads/writes remote channel state or 
  writes to local channel state, in that mutex lock as well. This is a bit of 
  a pain, but not really that bad.

  Additionally, NJClient::AudioProc() needs to be called from the audio thread.
  It is not necessary to do any sort of mutex protection around these calls, 
  though, as they are done internally.


  Some other notes:

    + Currently only OGG Vorbis is supported. There's hooks in there to add support
      for more formats, but the requirements for the formats are a little high, so
      currently OGG Vorbis is the only thing we've seen that would work well. And it
      really rocks for this application.

    + OK maybe that's it for now? :)

*/

#ifndef _NJCLIENT_H_
#define _NJCLIENT_H_

#ifdef _WIN32
#include <windows.h>
#else
#include <stdlib.h>
#include <memory.h>
#endif
#include <stdio.h>
#include <time.h>
#include <atomic>
#include "WDL/wdlstring.h"
#include "WDL/ptrlist.h"
#include "WDL/jnetlib/jnetlib.h"
#include "WDL/sha.h"
#include "WDL/rng.h"
#include "WDL/mutex.h"

#include "WDL/wavwrite.h"

#include "netmsg.h"


class I_NJEncoder;
class RemoteDownload;
class RemoteUser;
class RemoteUser_Channel;
class Local_Channel;
class DecodeState;
class BufferQueue;
class DecodeMediaBuffer;

// #define NJCLIENT_NO_XMIT_SUPPORT // might want to do this for njcast :)
//  it also removes mixed ogg writing support

class NJClient
{
  friend class RemoteDownload;
public:
  NJClient();
  ~NJClient();

  void Connect(char *host, char *user, char *pass);
  void Disconnect();

  // call Run() from your main (UI) thread
  int Run();// returns nonzero if sleep is OK

  char *GetErrorStr() { return m_errstr.Get(); }

  int IsAudioRunning() { return m_audio_enable; }
  // call AudioProc, (and only AudioProc) from your audio thread
  void AudioProc(float **inbuf, int innch, float **outbuf, int outnch, int len, int srate, bool justmonitor=false, bool isPlaying=true, bool isSeek=false, double cursessionpos=-1.0); // len is number of sample pairs or samples


  // basic configuration
  int   config_autosubscribe;
  int   config_savelocalaudio; // set 1 to save compressed files, set to 2 to save .wav files as well. 
                                // -1 makes it try to delete the remote .oggs as soon as possible
  int   config_savevideo; // with config_savelocalaudio>0: also keep each raw-data (video) download as
                          // <workdir>/<hex0>/<guid>.<fourcc>, bytes as received (the sync marker with the
                          // audio GUID is its first frame), plus a "video" line in clipsort.log. Default 0.

  float config_metronome,config_metronome_pan; // volume of metronome
  bool  config_metronome_mute;
  float config_mastervolume,config_masterpan; // master volume
  bool  config_mastermute;
  int   config_debug_level; 
  int   config_play_prebuffer; // -1 means play instantly, 0 means play when full file is there, otherwise refers to how many
                               // bytes of compressed source to have before play. the default value is 4096.
  // 1 (default): play a user's interval channels on the interval they were recorded in
  // (alignUserChannels, docs/CHANNEL_ALIGNMENT.md). 0: per-channel queues, as before.
  // Applies to receiving; senders always tag their interval GUIDs.
  int   config_align_channels;
  // A remote interval that began arriving less than this long (ms) before it would start
  // playing waits one more swap, so it plays a whole interval ahead of its stream instead
  // of breaking up at every network hiccup (lateStartAgeMs). Capped at a quarter of the
  // interval. Default 1500; 0 turns it off.
  double config_late_start_guard_ms;

  float GetOutputPeak(int ch=-1);

  enum { NJC_STATUS_DISCONNECTED=-3,NJC_STATUS_INVALIDAUTH=-2, NJC_STATUS_CANTCONNECT=-1, NJC_STATUS_OK=0, NJC_STATUS_PRECONNECT};
  int GetStatus();

  // Largest send backlog Run() saw since the last call (bytes, messages), then reset: a slow
  // uplink shows here before the queue fills and the connection drops.
  void TakeSendBacklogMax(int *bytes, int *messages);
  // Audio of remote user `useridx` played as silence since the last call because playback
  // reached their download still streaming in (their uplink or our downlink can't keep up):
  // ms on their worst channel, then reset.
  double TakeUserLateMs(int useridx);

  void SetWorkDir(char *path);
  char *GetWorkDir() { return m_workdir.Get(); }

  char *GetUser() { return m_user.Get(); }
  char *GetHostName() { return m_host.Get(); }
  bool GetServerVideoSupported() { return m_server_video_supported; }
  // Largest video the server allows (server_caps bits 2-4): 1 = up to 720p, 2 = up to
  // 1080p30. 0 when the server has no video. A video server that predates the field
  // sends 0 there, which means 720p.
  int GetServerVideoMaxTier() { return m_server_video_supported ? (m_server_video_max_tier > 0 ? m_server_video_max_tier : 1) : 0; }

  float GetActualBPM() { return (float) m_active_bpm; }
  int GetBPI() { return m_active_bpi; }
  void GetPosition(int *pos, int *length);  // positions in samples
  int GetLoopCount() { return m_loopcnt; }  
  unsigned int GetSessionPosition(); // returns milliseconds

  int HasUserInfoChanged() { if (m_userinfochange) { m_userinfochange=0; return 1; } return 0; }
  int GetNumUsers() { return m_remoteusers.GetSize(); }
#ifdef NINJAMCORE_TEST_HOOKS
  // Tests only (NINJAMCORE_TEST_HOOKS): at the next swap, hold remote `user`'s channel `ch` (its ds
  // waits unplayed) for `swaps` swaps, through the same path as a channel
  // rejoining the interval grid after voice chat.
  void TestRequestIntervalHold(const char *user, int ch, int swaps)
  {
    m_users_cs.Enter();
    m_test_hold_user.Set(user); m_test_hold_ch = ch; m_test_hold_swaps = swaps;
    m_users_cs.Leave();
  }
  // Tests only: send random interval GUIDs, as clients without interval tags do.
  void TestUntaggedGuids(bool on) { m_test_untagged_guids = on; }
#endif
  char *GetUserState(int idx, float *vol=0, float *pan=0, bool *mute=0);
  void SetUserState(int idx, bool setvol, float vol, bool setpan, float pan, bool setmute, bool mute);

  float GetUserChannelPeak(int useridx, int channelidx, int whichch=-1);
  int GetUserChannelDecodedNch(int useridx, int channelidx); // returns decoded Vorbis channel count (1=mono, 2=stereo, 0=not yet decoded)
  double GetUserSessionPos(int useridx, time_t *lastupdatetime, double *maxlen);
  char *GetUserChannelState(int useridx, int channelidx, bool *sub=0, float *vol=0, float *pan=0, bool *mute=0, bool *solo=0, int *outchannel=0, int *flags=0);
  void SetUserChannelState(int useridx, int channelidx, bool setsub, bool sub, bool setvol, float vol, bool setpan, float pan, bool setmute, bool mute, bool setsolo, bool solo, bool setoutch=false, int outchannel=0);
  int EnumUserChannels(int useridx, int i); // returns <0 if out of channels. start with i=0, and go upwards

  int GetMaxLocalChannels() { return m_max_localch; }
  void DeleteLocalChannel(int ch);
  int EnumLocalChannels(int i);
  float GetLocalChannelPeak(int ch, int whichch=-1);
  void SetLocalChannelProcessor(int ch, void (*cbf)(float *, int ns, void *), void *inst);
  void GetLocalChannelProcessor(int ch, void **func, void **inst);
  void SetLocalChannelInfo(int ch, const char *name, bool setsrcch, int srcch, bool setbitrate, int bitrate, bool setbcast, bool broadcast, bool setoutch=false, int outch=0, bool setflags=false, int flags=0);
  char *GetLocalChannelInfo(int ch, int *srcch, int *bitrate, bool *broadcast, int *outch=0, int *flags=0);
  void SetLocalChannelMonitoring(int ch, bool setvol, float vol, bool setpan, float pan, bool setmute, bool mute, bool setsolo, bool solo);
  // Gain applied to this local channel's source before it is broadcast and monitored
  // (default 1). Lets several local channels read the same input at different levels.
  void SetLocalChannelSendGain(int ch, float gain);
  int GetLocalChannelMonitoring(int ch, float *vol, float *pan, bool *mute, bool *solo); // 0 on success
  void NotifyServerOfChannelChange(); // call after any SetLocalChannel* that occur after initial connect

  void SetMetronomeChannel(int chidx) { m_metro_chidx=chidx; } // chidx&255 is stereo pair index, add 1024 for mono only
  void SetRemoteChannelOffset(int offs) { m_remote_chanoffs = offs; }
  void SetLocalChannelOffset(int offs) { m_local_chanoffs = offs; }

  int IsASoloActive() { return m_issoloactive; }

  void SetLogFile(char *name=NULL);

  void SetOggOutFile(FILE *fp, int srate, int nch, int bitrate=128);
  WaveWriter *waveWrite;


  void *LicenseAgreement_User;
  int (*LicenseAgreementCallback)(void *userData, const char *licensetext); // return TRUE if user accepts


  // messages you can send:
  // "MSG" "text"  - broadcast "text" to everybody
  // "PRIVMSG" "username" "text"  - send text to "username"
  void ChatMessage_Send(const char *parm1, const char *parm2, const char *parm3=NULL, const char *parm4=NULL, const char *parm5=NULL);

  // messages you can receive from this:
  // "MSG" "user" "text"   - message from user to everybody (including you!), or if user is empty, from the server
  // "PRIVMSG "user" "text"   - private message from user

  // usernames are not case sensitive, but message names ARE.

  // note that nparms is the MAX number of parms, you still can get NULL parms entries in there (though rarely)
  void (*ChatMessage_Callback)(void *userData, NJClient *inst, const char **parms, int nparms); 
  void *ChatMessage_User;


  // set these if you want to mix multiple channels into the output channel
  // return 0 if you want the default behavior
  int (*ChannelMixer)(void *userData, float **inbuf, int in_offset, int innch, int chidx, float *outbuf, int len);
  void *ChannelMixer_User;

  // Raw data channel support (for non-audio payloads like video)
  // eventType: 0=begin, 1=data, 2=end
  typedef void (*RawDataCallback)(void *userData, int eventType,
                                   const unsigned char *guid, unsigned int fourcc,
                                   const char *username, int chidx,
                                   const void *data, int dataLen);
  RawDataCallback RawData_Callback;
  void *RawData_User;

  // Send raw data: call Begin to start a new interval, then Write chunks, final Write with isEnd=true
  void RawDataSendBegin(unsigned char outGuid[16], unsigned int fourcc, int chidx, int estsize);
  void RawDataSendWrite(const unsigned char guid[16], const void *data, int dataLen, bool isEnd);

  // Called when audio interval swaps (audio starts playing new interval)
  typedef void (*IntervalSwapCallback)(void *userData);
  IntervalSwapCallback IntervalSwap_Callback;
  void *IntervalSwap_User;

  // Called from AudioProc() to deliver individual video frames at audio clock rate.
  // Each call delivers one raw H.264 chunk (or SPS/PPS for frameIndex==0).
  // userData, username, chidx, fourcc, frameIndex, frameCount, data, dataLen
  typedef void (*VideoFrameReadyCallback)(void *userData, const char *username, int chidx,
                                           unsigned int fourcc, int frameIndex, int totalFrames,
                                           const void *data, int dataLen);
  VideoFrameReadyCallback VideoFrameReady_Callback;
  void *VideoFrameReady_User;

  // Video channel management — interval BEGIN/END driven from on_new_interval()
  void SetVideoChannel(int chidx, unsigned int fourcc);
  void StopVideoChannel();
  void QueueVideoFrame(const void *data, int len);
  void SetVideoSPSPPS(const void *data, int len);

  // Reset every remote VideoRecvState so accumulated buffers and stale
  // GUID/sync state from a background interruption can't drift the
  // video-vs-audio alignment after foreground. Same cleanup as USER-LEAVE
  // but applied to all streams without removing them.
  void ResetAllVideoSyncState();
  // A remote user's audio channel switched voice chat on/off: drop that user's video queued
  // for the flushed audio (keeps the download in progress when going live).
  void resetVideoForModeChange(const char *username, bool toLive);

  WDL_Mutex m_remotechannel_rd_mutex;

  bool is_likely_lobby() const {
    return !m_max_localch && !m_remoteusers.GetSize();
  }

  int GetSampleRate() const { return m_srate; }
  int m_interval_pos;
    
protected:
  double output_peaklevel[2];

  void _reinit();

  void makeFilenameFromGuid(WDL_String *s, unsigned char *guid);

  void updateBPMinfo(int bpm, int bpi);
  void process_samples(float **inbuf, int innch, float **outbuf, int outnch, int len, int srate, int offset, int justmonitor, bool isPlaying, bool isSeek, double cursessionpos);
  void on_new_interval();
  void rejoinIntervalGrid(RemoteUser *user, int ch);
  int holdIntervalChannel(RemoteUser_Channel *chan, int swaps);
  void alignUserChannels(RemoteUser *user, unsigned int joined);
  double lateStartGuardMs() const;
  double lateStartAgeMs(RemoteUser *user) const;
  void makeIntervalGuid(unsigned char *guid, unsigned int interval, int chidx);
  void writeUserChanLog(const char *lbl, RemoteUser *user, RemoteUser_Channel *chan, int chanidx);

  void writeLog(const char *fmt, ...);

  WDL_String m_errstr;

  WDL_String m_workdir;
  int m_status;
  int m_max_localch;
  int m_connection_keepalive;
  int m_sync_interval_cnt; // debug: interval counter for sync logging
  bool m_server_video_supported; // server advertised video capability (bit 1 of server_caps)
  int m_server_video_max_tier; // largest video allowed (bits 2-4 of server_caps), 0 = not advertised
  FILE *m_logFile;
#ifndef NJCLIENT_NO_XMIT_SUPPORT
  FILE *m_oggWrite;
  I_NJEncoder *m_oggComp;
#endif

  WDL_String m_user, m_pass, m_host;
#ifdef NINJAMCORE_TEST_HOOKS
  WDL_String m_test_hold_user;
  int m_test_hold_ch = -1, m_test_hold_swaps = 0;
  bool m_test_untagged_guids = false;
#endif

  int m_in_auth;
  int m_bpm,m_bpi;
  int m_beatinfo_updated;
  int m_audio_enable;
  int m_srate;
  int m_userinfochange;
  int m_issoloactive;

  unsigned int m_session_pos_ms,m_session_pos_samples; // samples just keeps track of any samples lost to precision errors

  int m_loopcnt;
  unsigned char m_interval_tag_session[6]; // shared by this client's interval GUIDs (see makeIntervalGuid)
  bool m_interval_tag_session_set;
  int m_active_bpm, m_active_bpi;
  int m_interval_length;
  int m_metronome_state, m_metronome_tmp,m_metronome_interval;
  double m_metronome_pos;

  int m_metro_chidx, m_remote_chanoffs, m_local_chanoffs;

  DecodeState *start_decode(unsigned char *guid, int chanflags, unsigned int fourcc, DecodeMediaBuffer *decbuf);

  BufferQueue *m_wavebq;

  WDL_PtrList<Local_Channel> m_locchannels;

  void mixInChannel(RemoteUser *user, int chanidx,
                    bool muted, float vol, float pan, float **outbuf, int out_channel, 
                    int len, int srate, int outnch, int offs, double vudecay, bool isPlaying, bool isSeek, double playPos);

  WDL_Mutex m_users_cs, m_locchan_cs, m_log_cs, m_misc_cs;
  Net_Connection *m_netcon;
  int m_sendBacklogMaxBytes, m_sendBacklogMaxMsgs;
  // Messages waiting to go out right now, set by Run() for the audio and camera threads (which
  // must not touch m_netcon): video backs off before the queue fills (see QueueVideoFrame).
  std::atomic<int> m_uplinkQueueMsgs{0};
  WDL_PtrList<RemoteUser> m_remoteusers;
  WDL_PtrList<RemoteDownload> m_downloads;

  // Raw data send queue (thread-safe: any thread pushes, Run() drains under gsMtx)
  struct RawDataQueueItem {
    int type; // 0=begin, 1=data/end
    unsigned char guid[16];
    unsigned int fourcc;
    int chidx;
    int estsize;
    int flags; // &1 = end
    WDL_HeapBuf data;
  };
  WDL_PtrList<RawDataQueueItem> m_rawdata_sendq;
  WDL_Mutex m_rawdata_sendq_cs;

  // Raw data receive tracking
  struct RawDataDownloadTracker {
    unsigned char guid[16];
    unsigned int fourcc;
    char username[256];
    int chidx;
    FILE *archive_fp; // raw bytes of this download when the session archive keeps video
  };
  WDL_PtrList<RawDataDownloadTracker> m_rawdata_downloads;
  // Frees the raw-data download trackers of `username` (NULL = all), closing any archive file.
  // A download normally ends with its END; this covers a user who leaves or a disconnect first.
  void releaseRawDownloads(const char *username);

  WDL_HeapBuf tmpblock;
  WDL_HeapBuf m_sendgain_buf; // per-local-channel send gain scratch (L|R)

  // Video channel state — interval BEGIN/END managed by on_new_interval()
  bool m_video_active;
  unsigned int m_video_fourcc;
  int m_video_chidx;
  unsigned char m_video_guid[16];
  bool m_video_interval_open;
  // The uplink fell behind during this video interval: its remaining frames are dropped.
  std::atomic<bool> m_video_uplink_hold{false};
  WDL_HeapBuf m_video_spspps;
  WDL_Mutex m_video_spspps_cs;

  // Video receive pipeline — per-user buffers for multi-stream support.
  // Each remote video stream gets its own accumulating/next/playing pipeline.
  struct VideoRecvBuffer {
    WDL_HeapBuf data;
    WDL_TypedBuf<int> frameOffsets;
    int frameCount;
    char username[256];
    unsigned char guid[16];
    unsigned int fourcc;
    int chidx;
    int interval_seq; // receiver's interval counter at BEGIN time
    unsigned char audio_guid[16]; // sender's audio ch0 GUID for this interval (from marker chunk, zero=no marker)
    bool active;
    // Multi-write reassembly: when a logical frame is split across raw-data WRITEs by the
    // sender's MAX_ENC_BLOCKSIZE chunker, we accumulate bytes here until the frame is
    // complete. `pending_remaining` is bytes still expected before the in-progress frame
    // is finalized (frameCount++ happens at completion, not on every WRITE).
    int pending_remaining;
    int sender_seq; // sender's m_sync_interval_cnt for this interval (from 24B marker, -1=unknown)
    int total_frames; // frames in this interval once its download ended (0 = still arriving); paces it
    // awaiting only: audio_guid is the GUID of this interval's own audio (it waits for
    // channel alignment), so the video plays when that audio plays, not one swap later.
    bool own_audio;
    // awaiting only, tagged GUIDs: the interval number of this video's own audio (the
    // marker's interval + 1); it plays when the user's audio of that interval plays, matched
    // by interval and session, so a skipped or reordered audio interval can't pair it with
    // the wrong audio. -1 = match audio_guid as above.
    int own_interval;
    VideoRecvBuffer() : frameCount(0), fourcc(0), chidx(0), interval_seq(-1), active(false), pending_remaining(0), sender_seq(-1), total_frames(0), own_audio(false), own_interval(-1) { username[0] = 0; memset(guid, 0, 16); memset(audio_guid, 0, 16); }
    void reset() { data.Resize(0); frameOffsets.Resize(0); frameCount = 0; fourcc = 0; chidx = 0; interval_seq = -1; active = false; pending_remaining = 0; sender_seq = -1; total_frames = 0; own_audio = false; own_interval = -1; username[0] = 0; memset(guid, 0, 16); memset(audio_guid, 0, 16); }
    void copyFrom(const VideoRecvBuffer &src) {
      fourcc = src.fourcc; chidx = src.chidx; active = src.active; frameCount = src.frameCount;
      memcpy(username, src.username, sizeof(username));
      memcpy(guid, src.guid, 16);
      int sz = src.data.GetSize();
      data.Resize(sz, false);
      if (sz > 0) memcpy(data.Get(), src.data.Get(), sz);
      // All offsets, including the in-progress frame's start (frameCount + 1 entries
      // while pending_remaining > 0): copies happen mid-frame at interval swaps.
      const int noffs = src.frameOffsets.GetSize();
      frameOffsets.Resize(noffs, false);
      if (noffs > 0) memcpy(frameOffsets.Get(), src.frameOffsets.Get(), noffs * sizeof(int));
      interval_seq = src.interval_seq;
      memcpy(audio_guid, src.audio_guid, 16);
      pending_remaining = src.pending_remaining;
      sender_seq = src.sender_seq;
      total_frames = src.total_frames;
      own_audio = src.own_audio;
      own_interval = src.own_interval;
    }
  };

  // One frame held in the voice-chat video delay line. Enqueued on the net thread
  // (frame-on-arrival), released by the pump on the audio thread after deliver_at_ms.
  struct LiveDelayFrame {
    double deliver_at_ms;
    unsigned int fourcc;
    int frame_idx;
    int total_frames;
    WDL_HeapBuf data; // frame bytes, 4B length-prefix already stripped
  };

  // Per-user video receive state.
  // Pipeline: accumulating (during interval download) → next (after start/END) →
  // pending (1-swap defer to align with audio output) → playing. The pending slot adds
  // exactly one swap of latency so the video's first frame appears at the same moment
  // the matching audio becomes audible (audio's natural decoder/output-buffer lag is
  // ~1 interval). Going to 2 slots overshoots by one interval ("video se ve tarde").
  struct VideoRecvState {
    VideoRecvBuffer accumulating;
    VideoRecvBuffer next;
    VideoRecvBuffer pending; // matched at SWAP N, moves to playing at SWAP N+1
    VideoRecvBuffer playing;
    // Video whose audio is already in the receiver's queue (next_ds) but not yet
    // playing: the audio runs more than one interval behind (an extra interval
    // stays queued after a gap or a stalled audio clock). Held here, oldest first,
    // until its audio becomes ds, then it takes the DS path. Same depth as the
    // audio queue.
    VideoRecvBuffer awaiting[2];
    int awaiting_count;
    int frame_idx;
    int expected_frames;
    bool append_active;
    bool append_to_next;
    bool append_to_pending; // routing for late WRITEs when video is held in `pending` waiting for SWAP+1 promote
    unsigned char append_guid[16];
    // Stable identifiers — set at creation, never reset. accumulating's username/chidx
    // can be cleared by reset(), so we can't rely on those for stream lookup.
    char stream_username[256];
    int stream_chidx;
    char key[280]; // "username:chidx"
    int  empty_count;           // consecutive SWAPs with no video data
    int  hold_count;            // consecutive SWAPs where GUID mismatch held video
    unsigned char prev_ds_guid[16]; // ds->guid from the previous SWAP — video marker is 1 SWAP behind ds
    bool synced;                // true once we have aligned at least once via DS or PREV match
    int  last_played_sender_seq; // sender_seq of the last interval we played (-1 if never)
    unsigned char last_played_audio_guid[16]; // audio_guid of the last interval we played
    int  drop_resync_count;     // diagnostic: number of force-resyncs (HOLD cap exceeded)
    int  live_frame_idx;        // voice-chat (flags&2) live video: per-interval frame counter (reset on BEGIN) for frame-on-arrival delivery
    WDL_PtrList<LiveDelayFrame> live_delay_q; // voice-chat video delay line (~audio buffer depth) to align live video with audio
    VideoRecvState() : awaiting_count(0), frame_idx(0), expected_frames(0), append_active(false), append_to_next(false), append_to_pending(false), stream_chidx(0),
                       empty_count(0), hold_count(0), synced(false), last_played_sender_seq(-1), drop_resync_count(0), live_frame_idx(0) {
      memset(append_guid, 0, 16); key[0] = 0; stream_username[0] = 0; memset(prev_ds_guid, 0, 16);
      memset(last_played_audio_guid, 0, 16);
    }
    ~VideoRecvState() { live_delay_q.Empty(true); }
  };

  WDL_PtrList<VideoRecvState> m_video_streams;
  WDL_Mutex m_video_recv_cs;

  // Each remote audio channel's queue (ds, next_ds[0], next_ds[1]) as of the last
  // interval swap. Captured under m_users_cs in on_new_interval so video matching
  // can read it inside m_video_recv_cs without taking m_users_cs there (the Run
  // thread takes m_users_cs first, then m_video_recv_cs).
  struct AudioQueueEntry {
    char username[256];
    unsigned char guid[3][16]; // [0]=ds (playing), [1]=next_ds[0], [2]=next_ds[1]
    bool has[3];
    int hold; // swaps before ds starts (a channel rejoining the interval grid)
  };
  WDL_TypedBuf<AudioQueueEntry> m_audio_queue;
  // 0: the user's audio with this guid is playing; 1, 2: it is queued that many
  // intervals ahead; -1: not in the queue.
  int audioQueuePosition(const char *username, const unsigned char *guid) const;
  // The same for the user's tagged audio of interval `interval` from the session in
  // `sessionGuid` (makeIntervalGuid). Not queued: -1, with *passed set when the queue already
  // holds a later interval of that session (that audio was skipped or already played).
  int audioQueuePositionOfInterval(const char *username, const unsigned char *sessionGuid,
                                   unsigned int interval, bool *passed) const;

  VideoRecvState *findVideoStream(const char *username, int chidx);
  VideoRecvState *findOrCreateVideoStream(const char *username, int chidx);
  VideoRecvState *findVideoStreamByGUID(const unsigned char *guid);
  void removeVideoStream(const char *username, int chidx);
};



#define MAX_USER_CHANNELS 32
#define MAX_LOCAL_CHANNELS 32 // probably want to use NJClient::GetMaxLocalChannels() if determining when it's OK to add a channel,etc
#define DOWNLOAD_TIMEOUT 8


#endif//_NJCLIENT_H_
