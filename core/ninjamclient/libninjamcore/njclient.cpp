/*
    NINJAM - njclient.cpp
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

  For a full description of everything here, see njclient.h
*/


#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdarg.h>
#include <sys/time.h>
#ifndef _WIN32
#include <time.h>
#include <unistd.h>
#endif
#include "njclient.h"

// Monotonic-ish wall clock in milliseconds, for the voice-chat video delay line.
static double njc_now_ms() {
  struct timeval tv; gettimeofday(&tv, NULL);
  return (double)tv.tv_sec * 1000.0 + (double)tv.tv_usec / 1000.0;
}
#include "mpb.h"

// Video sync debug logging. On iOS routes via synclog_emit_oslog (defined in
// LoggerBridge.mm) which calls os_log with %{public}s — visible in Console.app
// without Apple's privacy masking. On other platforms falls back to stderr.
// No file mirror — read live from Console.
// Enabled only in Debug builds. SYNCLOG fires multiple lines per audio
// swap (per user, per video event) — fine for development, log spam in
// production. Xcode sets DEBUG=1 for the Debug config; Release builds
// leave it undefined and SYNCLOG compiles to a no-op.
#if defined(DEBUG)
#define SYNCLOG_ENABLED 1
#else
#define SYNCLOG_ENABLED 0
#endif
// NINJAMCORE_SYNCLOG_HOOK routes SYNCLOG through synclog_emit_oslog on any
// platform — the video-sync test harness provides it to capture events.
#if SYNCLOG_ENABLED && (defined(__APPLE__) || defined(NINJAMCORE_SYNCLOG_HOOK))
extern "C" void synclog_emit_oslog(const char *msg);
#define SYNCLOG(...) do { char _b[512]; snprintf(_b,sizeof(_b),"[SYNCLOG] " __VA_ARGS__); synclog_emit_oslog(_b); } while(0)
#elif SYNCLOG_ENABLED
#define SYNCLOG(...) do { fprintf(stderr, "[SYNCLOG] " __VA_ARGS__); fputc('\n', stderr); } while(0)
#else
#define SYNCLOG(...) ((void)0)
#endif
#include "WDL/pcmfmtcvt.h"
#include "WDL/wavwrite.h"
#include "WDL/wdlcstring.h"

#include "win32_utf8_compat.h"

#define NJ_ENCODER_FMT_TYPE MAKE_NJ_FOURCC('O','G','G','v')

#ifdef REANINJAM
#define WDL_VORBIS_INTERFACE_ONLY
#endif

#define VorbisEncoderInterface I_NJEncoder 
#define VorbisDecoderInterface I_NJDecoder 
#include "vorbisencdec.h"
#undef VorbisEncoderInterface
#undef VorbisDecoderInterface

#ifdef REANINJAM
  extern void *(*CreateVorbisEncoder)(int srate, int nch, int serno, float qv, int cbr, int minbr, int maxbr);
  extern void *(*CreateVorbisDecoder)();
  static void *__CreateVorbisEncoder(int srate, int nch, int bitrate, int serno)
  {
    float qv=0.0;
    if (nch == 2) bitrate=  (bitrate*5)/8;
    // at least for mono 44khz
    //-0.1 = ~40kbps
    //0.0 == ~64kbps
    //0.1 == 75
    //0.3 == 95
    //0.5 == 110
    //0.75== 140
    //1.0 == 240
 
    if (bitrate < 40) qv=-0.1f;
    else if (bitrate < 64) qv=-0.10f + (bitrate-40)*(0.10f/24.0f);
    else if (bitrate < 75) qv=(bitrate-64)*(0.1f/9.0f);
    else if (bitrate < 95) qv=0.1f+(bitrate-75)*(0.2f/20.0f);
    else if (bitrate < 110) qv=0.3f+(bitrate-95)*(0.2f/15.0f);
    else if (bitrate < 140) qv=0.5f+(bitrate-110)*(0.25f/30.0f);
    else qv=0.75f+(bitrate-140)*(0.25f/100.0f);

    if (qv<-0.10f)qv=-0.10f;
    if (qv>1.0f)qv=1.0f;
    return CreateVorbisEncoder(srate,nch,serno,qv,-1,-1,-1);

  }
  #define CreateNJEncoder(srate,ch,br,id) ((I_NJEncoder *)__CreateVorbisEncoder(srate,ch,br,id))
  #define CreateNJDecoder() ((I_NJDecoder *)CreateVorbisDecoder())
#else
  #define CreateNJEncoder(srate,ch,br,id) ((I_NJEncoder *)new VorbisEncoder(srate,ch,br,id))
  #define CreateNJDecoder() ((I_NJDecoder *)new VorbisDecoder)
#endif


#define SESSION_CHUNK_SIZE 2.0
#define LL_CHUNK_SIZE 2.0

#define MAKE_NJ_FOURCC(A,B,C,D) ((A) | ((B)<<8) | ((C)<<16) | ((D)<<24))

class DecodeMediaBuffer
{
public:
  DecodeMediaBuffer()
  {
    refcnt=1;
    rdpos=0;
    end_ms=0.0;
  }
  ~DecodeMediaBuffer()
  {
  }
  void AddRef() { refcnt++; }
  void Release() { if (!--refcnt) delete this; }

  void Write(const void *buf, int len)
  {
    mutex.Enter();
    m_buf.Add(buf,len);
    mutex.Leave();
  }

  // When the download's END arrived (njc_now_ms()); 0 while it is still streaming.
  // Written by the network thread once, read at the interval swap.
  volatile double end_ms;

  int Avail() { return m_buf.Available() - rdpos; }
  int Size() { return m_buf.Available(); }
  int Read(void *buf, int len)
  {
    mutex.Enter();
    int l=Avail();
    if (l >len)l=len;
    if (l>0) 
    {
      memcpy(buf,(char *)m_buf.Get()+rdpos,l);
      rdpos+=l;
    }
    mutex.Leave();
    return l;
  }

private:
  WDL_Mutex mutex;
  int rdpos;
  int refcnt;
  WDL_Queue m_buf;
};

struct overlapFadeState {
  overlapFadeState() { fade_nch=fade_sz=0; }

  int fade_nch, fade_sz;

  enum { MAX_FADE=128 };
  float fade_buf[MAX_FADE*2];
};

class DecodeState
{
  public:
    DecodeState() : decode_fp(0), decode_buf(0), decode_codec(0), 
                                           resample_state(0.0),
                                           is_voice_firstchk(false), begin_ms(0.0)
    { 
      memset(guid,0,sizeof(guid));
    }
    ~DecodeState()
    {
      delete decode_codec;
      decode_codec=0;
      if (decode_fp ) fclose(decode_fp);
      decode_fp=0;
      if (decode_buf) decode_buf->Release();
      decode_buf=0;

    }

    unsigned char guid[16];

    FILE *decode_fp;
    DecodeMediaBuffer *decode_buf;
    I_NJDecoder *decode_codec;
    double resample_state;

    bool is_voice_firstchk;
    double begin_ms; // when its download began (BEGIN arrived), njc_now_ms()

    void applyOverlap(overlapFadeState *s)
    {
      if (!s || !s->fade_sz || !decode_codec) return;
      int nch;
      for (;;)
      {
        nch = decode_codec->GetNumChannels();
        if (nch && decode_codec->Available() >= s->fade_sz * nch) break;

        if (runDecode()) break;
      }
      if (!nch) return;
      const int avail = decode_codec->Available()/nch;
      if (s->fade_nch == nch && s->fade_sz <= avail)
      {
        const int fade_sz = s->fade_sz;
        const float *fade_buf = s->fade_buf;
        float *p = decode_codec->Get();
        const double ifsz = 1.0 / (double) fade_sz;
        for (int x = 0; x < fade_sz; x ++)
        {
          const double s = (x+1) * ifsz;
          for (int y = 0; y < nch; y ++)
          {
            *p = *p * s + *fade_buf * (1.0-s);
            p++;
            fade_buf++;
          }
        }
      }
    }
    void calcOverlap(overlapFadeState *s)
    {
      if (!decode_codec) return;

      decode_codec->GenerateLappingSamples();
      const int nch = decode_codec->GetNumChannels();
      const int avail = decode_codec->Available();
      if (avail > 0 && nch > 0)
      {
        const float *rd = decode_codec->Get();
        if (rd)
        {
          int sz = avail / nch;
          if (sz > overlapFadeState::MAX_FADE) sz = overlapFadeState::MAX_FADE;
          float *wr = s->fade_buf;
          s->fade_sz = sz;
          const int fade_nch = wdl_min(nch,2);
          s->fade_nch = fade_nch;
          for (int x = 0; x < sz; x ++)
          {
            for (int y = 0; y < fade_nch; y ++)
              *wr++ = rd[y];
            rd += nch;
          }
        }
      }
    }
    bool runDecode(int sz=1024) // return true if eof
    {
      if (!decode_fp && !decode_buf) return true;

      int l;
      void *srcbuf = decode_codec->DecodeGetSrcBuffer(sz);
      if (!srcbuf) return true;

      if (decode_fp)
      {
        l=fread(srcbuf,1,sz,decode_fp);
        if (!l) clearerr(decode_fp);
      }
      else
      {
        l=decode_buf->Read(srcbuf,sz);
      }

      decode_codec->DecodeWrote(l);

      return !l;
    }
};

class ChannelSessionInfo
{
public:
  ChannelSessionInfo(const unsigned char *_guid, double st, double len)
  {
    memcpy(guid,_guid,16);
    start_time=st;
    length=len;
    offset=0.0;
  }
  ~ChannelSessionInfo()
  {
  }

  double start_time;
  double length;
  double offset;
  unsigned char guid[16];

};

class RemoteUser_Channel
{
  public:
    RemoteUser_Channel();
    ~RemoteUser_Channel();

    float volume, pan;
    int out_chan_index;

    int flags;

    WDL_String name;

    // decode/mixer state, used by mixer
    int dump_samples;
    DecodeState *ds;
    DecodeState *next_ds[2]; // prepared by main thread, for audio thread
    // Queue restarted from empty (left voice chat, or subscribed again): its first
    // interval must join the queue position of the user's other interval channels
    // (rejoinIntervalGrid).
    // 0 = no, 1 = pending, 2 = pending, waiting for a silent sibling (logged).
    int rejoin_grid;
    // Swaps that ds waits, unplayed, before it starts (set by rejoinIntervalGrid).
    int hold_swaps;
    // Output samples played as silence since playback caught up with a download still
    // streaming in (0 = playing fine). Logged as audio STARVE.
    double starve_samples;
    // The same silence in ms, summed until NJClient::TakeUserLateMs reads it.
    double late_ms;

    double decode_peak_vol[2];

    double curds_lenleft;

    void AddSessionInfo(const unsigned char *guid, double st, double len);
    bool GetSessionInfo(double time, unsigned char *guid, double *offs, double *len, double mv);
    double GetMaxLength()
    {
      ChannelSessionInfo *p=sessioninfo.Get(sessioninfo.GetSize()-1);
      if (!p) return -1.0;
      return p->start_time + p->length;
    }
    void ClearSessionInfo()
    {
      sessionlist_mutex.Enter();
      sessioninfo.Empty(true);
      sessionlist_mutex.Leave();
    }

  private:
    WDL_Mutex sessionlist_mutex;
    WDL_PtrList<ChannelSessionInfo> sessioninfo;

};


class RemoteUser
{
public:
  RemoteUser() : muted(0), volume(1.0f), pan(0.0f), submask(0), mutedmask(0), solomask(0), last_session_pos(-1.0), last_session_pos_updtime(0), chanpresentmask(0) { }
  ~RemoteUser() { }

  bool muted;
  float volume;
  float pan;
  WDL_String name;
  int submask;
  int chanpresentmask;
  int mutedmask;
  int solomask;
  double last_session_pos;
  time_t last_session_pos_updtime;
  RemoteUser_Channel channels[MAX_USER_CHANNELS];
};


class RemoteDownload
{
public:
  RemoteDownload();
  ~RemoteDownload();

  void Close();
  void Open(NJClient *parent, unsigned int fourcc, bool forceToDisk);
  void Write(const void *buf, int len);
  void startPlaying(int force=0); // call this with 1 to make sure it gets played ASAP, or let RemoteDownload call it automatically

  time_t last_time;
  unsigned char guid[16];

  int chidx;
  WDL_String username;
  int playtime;
  double begin_ms;

private:
  unsigned int m_fourcc;
  NJClient *m_parent;
  FILE *m_fp;
  DecodeMediaBuffer *m_decbuf;
};



class BufferQueue
{
  public:
    BufferQueue() { }
    ~BufferQueue() 
    { 
      Clear();
    }

    void AddBlock(int attr, double blockstart, float *samples, int len, float *samples2=NULL);
    int GetBlock(WDL_HeapBuf **b, int *attr=NULL, double *startpos=NULL); // return 0 if got one, 1 if none avail
    void DisposeBlock(WDL_HeapBuf *b);

    typedef struct
    {
      int attr;
      double startpos;
    } AttrStruct;

    void Clear()
    {
      m_emptybufs.Empty(true);
      m_emptybufs_attr.Empty(true);
      m_samplequeue.Empty(true);
    }

//  private:
    WDL_PtrList<WDL_HeapBuf> m_samplequeue; // a list of pointers, with NULL to define spaces
    WDL_PtrList<WDL_HeapBuf> m_emptybufs;
    WDL_PtrList<WDL_HeapBuf> m_emptybufs_attr;
    WDL_Mutex m_cs;
};


class Local_Channel
{
public:
  Local_Channel();
  ~Local_Channel();

  int channel_idx;

  int src_channel; // 0 or 1 etc.. &1024 = stereo!
  float send_gain; // applied to the source before broadcast + monitor (SetLocalChannelSendGain)
  int bitrate;

  float volume;
  float pan;
  bool muted;
  bool solo;

  //?
  // mode flag. 0=silence, 1=broadcasting
  bool broadcasting; //takes effect next loop



  // internal state. should ONLY be used by the audio thread.
  bool bcast_active;


  void (*cbf)(float *, int ns, void *);
  void *cbf_inst;

  BufferQueue m_bq;

  double decode_peak_vol[2];
  bool m_need_header;
  int out_chan_index;
  int flags;

#ifndef NJCLIENT_NO_XMIT_SUPPORT
  I_NJEncoder  *m_enc;
  int m_enc_bitrate_used;
  int m_enc_nch_used;
  Net_Message *m_enc_header_needsend;
#endif
  
  WDL_String name;
  RemoteDownload m_curwritefile;
  double m_curwritefile_starttime;
  double m_curwritefile_writelen;
  double m_curwritefile_curbuflen;
  WaveWriter *m_wavewritefile;

  //DecodeState too, eventually
};







#define MIN_ENC_BLOCKSIZE 2048
// Reverted 2026-04-30 back to original 9216 because the upstream NINJAM server kicks clients
// whose `mpb_client_upload_interval_write` payloads exceed this — disconnects with reason -3.
// iOS 26 H.264 IDRs (12–17 KB) still get fragmented into multiple writes here, and the
// receiver below treats each WRITE as a separate frame (frameCount++ per write), which
// breaks decoding of large IDRs. Real fix is RX-side reassembly (TODO: see project memory
// `ios26-multinal-video-fix.md`); short-term mitigations are lowering video bitrate or
// keyframe interval so IDRs stay under 9216.
#define MAX_ENC_BLOCKSIZE (8192+1024)

// Video backs off before the send queue reaches NET_CON_MAX_MESSAGES, where the next Send fails
// the connection: on a slow uplink (a struggling Wi-Fi) audio still fits, audio + video doesn't.
// Past VIDEO_UPLINK_HOLD_MSGS the rest of the interval's frames are dropped (the next interval
// starts with a keyframe); an interval that starts past VIDEO_UPLINK_SKIP_MSGS sends no video.
#define VIDEO_UPLINK_HOLD_MSGS (NET_CON_MAX_MESSAGES/4)
#define VIDEO_UPLINK_SKIP_MSGS (NET_CON_MAX_MESSAGES/8)
#define DEFAULT_CONFIG_PREBUFFER  8192
#define LIVE_PREBUFFER 128
#define LIVE_ENC_BLOCKSIZE1 2048
#define LIVE_ENC_BLOCKSIZE2 64
// Voice-chat live video delay line: NINJAM voice-chat audio keeps a ~0.75s jitter
// buffer (srate*3/4, see mixInChannel), so frame-on-arrival video would run ~0.75s
// ahead of the audio. Hold each live video frame this long so it lands in sync with
// the audio, without the interval quantization of the SWAP path. Tune to match the
// audio buffer depth if that constant changes.
#define VIDEO_LIVE_DELAY_MS 750.0


#define NJ_PORT 2049

static unsigned char zero_guid[16];


static void guidtostr(const unsigned char *guid, char *str)
{
  int x;
  for (x = 0; x < 16; x ++) sprintf(str+x*2,"%02x",guid[x]);
}
static bool strtoguid(const char *str, unsigned char *guid)
{
  int n=16;
  while(n--)
  {
    unsigned char v=0;
    if (str[0]>='0' && str[0]<='9') v+=str[0]-'0';
    else if (str[0]>='a' && str[0]<='f') v+=10 + str[0]-'a';
    else if (str[0]>='A' && str[0]<='F') v+=10 + str[0]-'A';
    else return false;
    v<<=4;

    str++;
    if (str[0]>='0' && str[0]<='9') v+=str[0]-'0';
    else if (str[0]>='a' && str[0]<='f') v+=10 + str[0]-'a';
    else if (str[0]>='A' && str[0]<='F') v+=10 + str[0]-'A';
    else return false;

    str++;
    *guid++=v;
  }
  return true;
}

// Interval GUIDs that say which interval they were recorded in. An interval-mode
// channel's GUID is otherwise random, so a receiver can't tell which of a user's
// channels belong together, and each channel's queue drifts on its own (a muted
// channel only becomes playable at the interval's END, a loud one after its first
// upload block). Layout (docs/CHANNEL_ALIGNMENT.md §2): [0..1] random [2..7] session
// (random, per connection) [8..11] interval number (big-endian) [12..13] 'N','Z'
// [14] version 1 [15] channel. The leading random bytes keep GUID prefixes (logs,
// archive directories) distinct. Still unique per channel and opaque to other
// clients and to the server.
static const unsigned char kIntervalTagMagic0='N', kIntervalTagMagic1='Z', kIntervalTagVersion=1;
static const int kIntervalTagSession=2, kIntervalTagSessionLen=6;

static bool intervalGuidTag(const unsigned char *g, unsigned int *interval)
{
  if (g[12]!=kIntervalTagMagic0 || g[13]!=kIntervalTagMagic1 || g[14]!=kIntervalTagVersion) return false;
  if (interval) *interval=((unsigned int)g[8]<<24)|((unsigned int)g[9]<<16)|((unsigned int)g[10]<<8)|g[11];
  return true;
}

static char *guidtostr_tmp(unsigned char *guid)
{
  static char tmp[64];
  guidtostr(guid,tmp);
  return tmp;
}


static int is_type_char_valid(int c)
{
  c&=0xff;
  return (c >= 'a' && c <= 'z') ||
         (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') ||
         c == ' ' || c == '-' || 
         c == '.' || c == '_';
}

static int is_type_valid(unsigned int t)
{
  return (t&0xff) != ' ' &&
          is_type_char_valid(t>>24) &&
          is_type_char_valid(t>>16) &&
          is_type_char_valid(t>>8) &&
          is_type_char_valid(t);
}


static void type_to_string(unsigned int t, char *out)
{
  if (is_type_valid(t))
  {
    out[0]=(t)&0xff;
    out[1]=(t>>8)&0xff;
    out[2]=(t>>16)&0xff;
    out[3]=' ';//(t>>24)&0xff;
    out[4]=0;
    int x=3;
    while (out[x]==' ' && x > 0) out[x--]=0;
  }
  else *out=0;
}

static unsigned int string_to_type(char *in)
{
  int n;
  unsigned int ret=*in;
  if (*in == ' ' || !is_type_char_valid(*in)) return 0;
  in++;
  for (n = 0; n < 3; n ++)
  {
    if (!is_type_char_valid(*in)) break;
    ret|=(*in<<(8+8*n));
    in++;
  }
  if (*in) return 0;
  return ret;
}


void NJClient::makeFilenameFromGuid(WDL_String *s, unsigned char *guid)
{
  char buf[256];
  guidtostr(guid,buf);

  s->Set(m_workdir.Get());
  //if (config_savelocalaudio>0)
  {
  #ifdef _WIN32
    char tmp[3]={buf[0],'\\',0};
  #else
    char tmp[3]={buf[0],'/',0};
  #endif
    s->Append(tmp);
  }
  s->Append(buf);
}




NJClient::NJClient()
{
  m_wavebq=new BufferQueue;
  m_userinfochange=0;
  m_loopcnt=0;
  m_srate=48000;
#ifdef _WIN32
  DWORD v=GetTickCount();
  WDL_RNG_addentropy(&v,sizeof(v));
  v=(DWORD)time(NULL);
  WDL_RNG_addentropy(&v,sizeof(v));
#else
  // time(NULL) alone (1 s resolution) made every client created in the same second
  // generate the same interval GUID sequence; receivers key downloads by GUID, so two
  // users joining in the same second had their streams mixed up (video of one lost).
  // Mix in a high-resolution clock, the process id and this instance's address.
  time_t v=time(NULL);
  WDL_RNG_addentropy(&v,sizeof(v));
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  WDL_RNG_addentropy(&ts,sizeof(ts));
  clock_gettime(CLOCK_MONOTONIC, &ts);
  WDL_RNG_addentropy(&ts,sizeof(ts));
  pid_t pid=getpid();
  WDL_RNG_addentropy(&pid,sizeof(pid));
  void *self=this;
  WDL_RNG_addentropy(&self,sizeof(self));
#endif

  config_autosubscribe=1;
  config_savelocalaudio=0;
  config_savevideo=0;
  config_metronome=0.5f;
  config_metronome_pan=0.0f;
  config_metronome_mute=false;
  config_debug_level=0;
  config_mastervolume=1.0f;
  config_masterpan=0.0f;
  config_mastermute=false;
  config_play_prebuffer=DEFAULT_CONFIG_PREBUFFER;
  config_late_start_guard_ms=1500.0;
  config_align_channels=1;
  m_sync_interval_cnt=0;
  m_interval_tag_session_set=false;


  LicenseAgreement_User=0;
  LicenseAgreementCallback=0;
  ChatMessage_Callback=0;
  ChatMessage_User=0;
  ChannelMixer=0;
  ChannelMixer_User=0;
  RawData_Callback=0;
  RawData_User=0;
  IntervalSwap_Callback=0;
  IntervalSwap_User=0;
  VideoFrameReady_Callback=0;
  VideoFrameReady_User=0;

  m_video_active=false;
  m_video_fourcc=0;
  m_video_chidx=0;
  memset(m_video_guid,0,16);
  m_video_interval_open=false;

  waveWrite=0;
#ifndef NJCLIENT_NO_XMIT_SUPPORT
  m_oggWrite=0;
  m_oggComp=0;
#endif
  m_logFile=0;

  m_issoloactive=0;
  m_netcon=0;
  m_sendBacklogMaxBytes=m_sendBacklogMaxMsgs=0;

  m_metro_chidx = 0;
  m_remote_chanoffs = 0;
  m_local_chanoffs = 0;

  _reinit();

  m_session_pos_ms=m_session_pos_samples=0;
}

void NJClient::_reinit()
{
  m_max_localch=MAX_LOCAL_CHANNELS;
  output_peaklevel[0]=output_peaklevel[1]=0.0;

  m_connection_keepalive=0;
  m_server_video_supported=false;
  m_server_video_max_tier=0;
  m_status=-1;

  m_in_auth=0;

  m_bpm=120;
  m_bpi=32;
  
  m_beatinfo_updated=1;

  m_audio_enable=0;

  m_active_bpm=120;
  m_active_bpi=32;
  m_interval_length=1000;
  m_interval_pos=-1;
  m_metronome_pos=0.0;
  m_metronome_state=0;
  m_metronome_tmp=0;
  m_metronome_interval=0;

  m_issoloactive&=~1;

  int x;
  for (x = 0; x < m_locchannels.GetSize(); x ++)
  {
    Local_Channel *c=m_locchannels.Get(x);
    c->channel_idx = x; // normalize the channel indices on connect/disconnect
    c->decode_peak_vol[0]=0.0f;
    c->decode_peak_vol[1]=0.0f;
  }

}


void NJClient::writeLog(const char *fmt, ...)
{
  if (m_logFile)
  {
    va_list ap;
    va_start(ap,fmt);

    m_log_cs.Enter();
    if (m_logFile) vfprintf(m_logFile,fmt,ap);
    m_log_cs.Leave();

    va_end(ap);

  }


}

static FILE* fopenUTF8(const char* filename, const char* mode) {
    // On macOS, standard fopen supports UTF-8 paths
    return fopen(filename, mode);
}

void NJClient::SetLogFile(char *name)
{
  m_log_cs.Enter();
  if (m_logFile) fclose(m_logFile);
  m_logFile=0;
  if (name && *name)
  {
    if (!strstr(name,"\\") && !strstr(name,"/") && !strstr(name,":"))
    {
      WDL_String s(m_workdir.Get());
      s.Append(name);
      m_logFile=fopenUTF8(s.Get(),"a+t");
    }
    else
      m_logFile=fopenUTF8(name,"a+t");
  }
  m_log_cs.Leave();
}


NJClient::~NJClient()
{
  delete m_netcon;
  m_netcon=0;

  delete waveWrite;
  SetOggOutFile(NULL,0,0);

  if (m_logFile)
  {
    writeLog("end\n");
    fclose(m_logFile);
    m_logFile=0;
  }

  int x;
  for (x = 0; x < m_remoteusers.GetSize(); x ++) delete m_remoteusers.Get(x);
  m_remoteusers.Empty();
  for (x = 0; x < m_downloads.GetSize(); x ++) delete m_downloads.Get(x);
  m_downloads.Empty();
  for (x = 0; x < m_locchannels.GetSize(); x ++) delete m_locchannels.Get(x);
  m_locchannels.Empty();
  for (x = 0; x < m_rawdata_sendq.GetSize(); x ++) delete m_rawdata_sendq.Get(x);
  m_rawdata_sendq.Empty();
  releaseRawDownloads(NULL);

  delete m_wavebq;
}


void NJClient::updateBPMinfo(int bpm, int bpi)
{
  // reject nonsense beat info from the wire: bpm<=0 divides by zero when
  // computing the interval length, bpi<=0 in the metronome interval
  if (bpm <= 0 || bpi <= 0) return;
  m_misc_cs.Enter();
  m_bpm=bpm;
  m_bpi=bpi;
  m_beatinfo_updated=1;
  m_misc_cs.Leave();
}


void NJClient::GetPosition(int *pos, int *length)  // positions in samples
{ 
  if (length) *length=m_interval_length; 
  if (pos && (*pos=m_interval_pos)<0) *pos=0;
}

unsigned int NJClient::GetSessionPosition()// returns milliseconds
{
  unsigned int a=m_session_pos_ms;
  if (m_srate)
    a+=(m_session_pos_samples*1000)/m_srate;
  return a;
}

void NJClient::AudioProc(float **inbuf, int innch, float **outbuf, int outnch, int len, int srate, bool justmonitor, bool isPlaying, bool isSeek, double cursessionpos)
{
  // Only on a change: Run() reads m_srate on the network thread (new encoders), and rewriting
  // the same value every audio callback is still a data race.
  if (m_srate != srate) m_srate=srate;
  // zero output
  int x;
  for (x = 0; x < outnch; x ++) memset(outbuf[x],0,sizeof(float)*len);

  if (!m_audio_enable||justmonitor || 
      (!m_max_localch && !m_remoteusers.GetSize()) // in a lobby, effectively
      )
  {
    process_samples(inbuf,innch,outbuf,outnch,len,srate,0,1,isPlaying,isSeek,cursessionpos);
    return;
  }

  if (srate>0)
  {
    unsigned int spl=m_session_pos_samples;
    unsigned int sec=m_session_pos_ms;

    spl += len;
    if (spl >= (unsigned int)srate)
    {
      sec += (spl/srate)*1000;
      spl %= srate;
    }
    // writing these both like this reduces the chance that the 
    // main thread will read them and get a mix. still possible, tho,
    // but super unlikely
    m_session_pos_samples=spl;
    m_session_pos_ms=sec;
  }



  int offs=0;

  while (len > 0)
  {
    int x=m_interval_length-m_interval_pos;
    if (!x || m_interval_pos < 0)
    {
      m_misc_cs.Enter();
      if (m_beatinfo_updated)
      {
        double v=(double)m_bpm*(1.0/60.0);
        // beats per second

        // (beats/interval) / (beats/sec)
        v = (double) m_bpi / v;

        // seconds/interval

        // samples/interval
        v *= (double) srate;

        m_beatinfo_updated=0;
        // bpm/bpi come off the wire as uint16: large values give an interval
        // that doesn't fit the sample count, so keep the previous beat info
        if (v >= 1.0 && v <= (double)INT_MAX)
        {
          m_interval_length = (int)v;
          //m_interval_length-=m_interval_length%1152;//hack
          m_active_bpm=m_bpm;
          m_active_bpi=m_bpi;
          m_metronome_interval=(int) ((double)m_interval_length / (double)m_active_bpi);
        }
        else
        {
          // interval doesn't fit in an int; keep the previous beat info
          m_bpm=m_active_bpm;
          m_bpi=m_active_bpi;
        }
      }
      m_misc_cs.Leave();

      // new buffer time
      on_new_interval();

      m_interval_pos=0;
      x=m_interval_length;
    }

    if (x > len) x=len;

    process_samples(inbuf,innch,outbuf,outnch,x,srate,offs,0,isPlaying,isSeek,cursessionpos);

    m_interval_pos+=x;

    // Video frame delivery — per-user, expected-FPS pacing.
    if (VideoFrameReady_Callback && m_interval_length > 0)
    {
      // Always hold m_video_recv_cs across the whole delivery loop. The
      // previous conditional (only when some stream had append_active &&
      // !append_to_next) was insufficient: even outside that window,
      // RawData_Callback on the Run() thread can mutate vs->playing.data
      // (e.g. END finalizing into playing, or WDL_HeapBuf realloc on
      // append) between our bounds check and the callback's memcpy.
      // Symptom: EXC_BAD_ACCESS in _platform_memmove from
      // Data(bytes:count:) inside the Swift VideoFrameReady_Callback on
      // iOS 26 (testflight crashes #13/#14). Holding the lock keeps the
      // source bytes valid for the duration of the callback's copy.
      m_video_recv_cs.Enter();

      for (int vi = 0; vi < m_video_streams.GetSize(); vi++)
      {
        VideoRecvState *vs = m_video_streams.Get(vi);
        if (!vs) continue;

        // Voice-chat live video: release delayed frames whose hold time elapsed, so
        // the live video lands in sync with the ~0.75s-buffered voice-chat audio.
        if (vs->live_delay_q.GetSize() > 0) {
          double now = njc_now_ms();
          while (vs->live_delay_q.GetSize() > 0) {
            LiveDelayFrame *df = vs->live_delay_q.Get(0);
            if (df->deliver_at_ms > now) break;
            if (VideoFrameReady_Callback && df->data.GetSize() > 0) {
              VideoFrameReady_Callback(VideoFrameReady_User,
                vs->stream_username, vs->stream_chidx, df->fourcc,
                df->frame_idx, df->total_frames, df->data.Get(), df->data.GetSize());
            }
            vs->live_delay_q.Delete(0, true);
          }
        }

        int readyFrames = vs->playing.active ? vs->playing.frameCount : 0;
        // Pace by this interval's own frame count once its download ended; until
        // then, by the last finished interval's count.
        int expected = vs->playing.total_frames > 0 ? vs->playing.total_frames :
                       vs->expected_frames > 0 ? vs->expected_frames : readyFrames;

        if (readyFrames > 0 && expected > 0)
        {
          // Pacing: frame 0 = sender interval marker (4 bytes, no visual).
          // Frame 1 = SPS/PPS (decoder setup, no visual). Frame 2 = IDR (first visible).
          // Deliver 0-2 immediately at swap. Frames 3..N pace evenly.
          int videoSlots = expected > 2 ? expected - 2 : 1;
          while (vs->frame_idx < readyFrames)
          {
            int threshold;
            if (vs->frame_idx <= 2) {
              threshold = 0;
            } else {
              threshold = (int)((int64_t)(vs->frame_idx - 2) * m_interval_length / videoSlots);
            }
            if (m_interval_pos >= threshold)
            {
              int offset = vs->playing.frameOffsets.Get()[vs->frame_idx];
              int dataStart = offset + 4;
              int nextOffset = (vs->frame_idx + 1 < readyFrames)
                ? vs->playing.frameOffsets.Get()[vs->frame_idx + 1]
                : vs->playing.data.GetSize();
              int frameLen = nextOffset - dataStart;
              if (frameLen > 0 && dataStart < vs->playing.data.GetSize())
              {
                VideoFrameReady_Callback(VideoFrameReady_User,
                  vs->playing.username, vs->playing.chidx,
                  vs->playing.fourcc, vs->frame_idx, expected,
                  (char*)vs->playing.data.Get() + dataStart, frameLen);
              }
              vs->frame_idx++;
            }
            else break;
          }
        }
      }

      m_video_recv_cs.Leave();
    }

    offs += x;
    len -= x;

    if (len>0 && cursessionpos > -1.0)
    {
      isSeek=false;
      cursessionpos += x/(double)srate;
    }
  }  

}


void NJClient::Disconnect()
{
  m_errstr.Set("");
  m_host.Set("");
  m_user.Set("");
  m_pass.Set("");
  delete m_netcon;
  m_netcon=0;

  // So does the send backlog (TakeSendBacklogMax): a reconnect must not report the old socket's.
  m_sendBacklogMaxBytes=m_sendBacklogMaxMsgs=0;
  m_uplinkQueueMsgs.store(0, std::memory_order_relaxed);

  // Raw data still queued belongs to this connection's intervals.
  m_rawdata_sendq_cs.Enter();
  m_rawdata_sendq.Empty(true);
  m_rawdata_sendq_cs.Leave();

  int x;
  for (x=0;x<m_remoteusers.GetSize(); x++) delete m_remoteusers.Get(x);
  m_remoteusers.Empty();
  if (x) m_userinfochange=1; // if we removed users, notify parent

  for (x = 0; x < m_downloads.GetSize(); x ++) delete m_downloads.Get(x);
  releaseRawDownloads(NULL); // their END never comes after a disconnect


  for (x = 0; x < m_locchannels.GetSize(); x ++) 
  {
    Local_Channel *c=m_locchannels.Get(x);
    delete c->m_wavewritefile;
    c->m_wavewritefile=0;
    c->m_curwritefile.Close();

#ifndef NJCLIENT_NO_XMIT_SUPPORT
    delete c->m_enc;
    c->m_enc=0;
    delete c->m_enc_header_needsend;
    c->m_enc_header_needsend=0;
#endif

    c->m_bq.Clear();
  }
  m_downloads.Empty();

  m_wavebq->Clear();

  _reinit();
}

void NJClient::Connect(char *host, char *user, char *pass)
{
  Disconnect();
  m_interval_tag_session_set=false; // a new session id per connection (makeIntervalGuid)

  m_session_pos_ms=m_session_pos_samples=0;

  m_host.Set(host);
  m_user.Set(user);
  m_pass.Set(pass);

  WDL_String tmp(m_host.Get());
  int port=NJ_PORT;
  char *p=strstr(tmp.Get(),":");
  if (p)
  {
    *p=0;
    port=atoi(++p);
    if (!port) port=NJ_PORT;
  }
  JNL_Connection *c=new JNL_Connection(JNL_CONNECTION_AUTODNS,65536,65536);
  c->connect(tmp.Get(),port);
  m_netcon = new Net_Connection;
  m_netcon->attach(c);
  m_netcon->HoldKeepAliveUntilFirstMessage(); // the login answer must be our first message

  m_status=0;
  m_in_auth=0; // a connection that died during its login must not count as answered here
}

int NJClient::GetStatus()
{
  if (!m_status || m_status == -1) return NJC_STATUS_PRECONNECT;
  if (m_status == 1000) return NJC_STATUS_CANTCONNECT;
  if (m_status == 1001) return NJC_STATUS_INVALIDAUTH;
  if (m_status == 1002) return NJC_STATUS_DISCONNECTED;

  return NJC_STATUS_OK;
}

static char getConfigStringQuoteChar(const char *p) // from WDL/projectcontext.cpp
{
  if (!p || !*p) return '"';

  char fc = *p;
  int flags=0;
  while (*p && flags!=15)
  {
    char c=*p++;
    if (c=='"') flags|=1;
    else if (c=='\'') flags|=2;
    else if (c=='`') flags|=4;
    else if (c == ' ' || c == '\t' || c == '\n' || c == '\r') flags |= 8;
  }
  if (!(flags & 8) && fc != '"' && fc != '\'' && fc != '`' && fc != '#' && fc != ';') return ' ';
  if (!(flags & 1)) return '"';
  if (!(flags & 2)) return '\'';
  if (!(flags & 4)) return '`';
  return 0;
}

void NJClient::TakeSendBacklogMax(int *bytes, int *messages)
{
  if (bytes) *bytes=m_sendBacklogMaxBytes;
  if (messages) *messages=m_sendBacklogMaxMsgs;
  m_sendBacklogMaxBytes=m_sendBacklogMaxMsgs=0;
}

double NJClient::TakeUserLateMs(int useridx)
{
  double worst=0.0;
  m_users_cs.Enter();
  RemoteUser *user=m_remoteusers.Get(useridx);
  if (user)
    for (int ch = 0; ch < MAX_USER_CHANNELS; ch ++)
    {
      if (user->channels[ch].late_ms > worst) worst=user->channels[ch].late_ms;
      user->channels[ch].late_ms=0.0;
    }
  m_users_cs.Leave();
  return worst;
}

int NJClient::Run() // nonzero if sleep ok
{
  WDL_HeapBuf *p=0;
  while (!m_wavebq->GetBlock(&p))
  {
    if (p)
    {
      float *f=(float*)p->Get();
      int hl=p->GetSize()/(2*sizeof(float));
      float *outbuf[2]={f,f+hl};
#ifndef NJCLIENT_NO_XMIT_SUPPORT
      if (m_oggWrite&&m_oggComp)
      {
        m_oggComp->Encode(f,hl,1,hl);
        if (!f || hl <= 0 || !m_oggComp) {
            // debug print o simplemente saltear
            break;
        }
        if (m_oggComp->Available())
        {
          fwrite((char *)m_oggComp->Get(),1,m_oggComp->Available(),m_oggWrite);
          m_oggComp->Advance(m_oggComp->Available());
          m_oggComp->Compact();
        }
      }
#endif
      if (waveWrite)
      {
        waveWrite->WriteFloatsNI(outbuf,0,hl);
      }
      m_wavebq->DisposeBlock(p);
    }
  }
//    
  int wantsleep=1;

  if (m_netcon)
  {
    Net_Message *msg=m_netcon->Run(&wantsleep);
    {
      const int backlog=m_netcon->GetSendBacklogBytes(), queued=m_netcon->GetSendQueueMessages();
      if (backlog > m_sendBacklogMaxBytes) m_sendBacklogMaxBytes=backlog;
      if (queued > m_sendBacklogMaxMsgs) m_sendBacklogMaxMsgs=queued;
      m_uplinkQueueMsgs.store(queued, std::memory_order_relaxed);
    }
    if (!msg)
    {
      if (m_netcon->GetStatus())
      {
        m_audio_enable=0;
        if (m_in_auth)  m_status=1001;
        if (m_status > 0 && m_status < 1000)
        {
          // The server closed the socket (it replaced us with a new login under the same name,
          // kicked us, or restarted) rather than the network going silent (keepalive timeout,
          // m_error): say so, so a client can tell it apart from a lost connection.
          JNL_IConnection *con=m_netcon->GetConnection();
          if (m_netcon->GetStatus() == 1 && con && con->get_state() >= JNL_Connection::STATE_CLOSING)
            m_errstr.Set("closed by server");
          m_status=1002; // after the reason, so whoever sees the status reads it too
        }
        if (m_status == 0) m_status=1000;
        return 1;
      }
    }
    else
    {
      msg->addRef();

      switch (msg->get_type())
      {
        case MESSAGE_SERVER_AUTH_CHALLENGE:
          {
            mpb_server_auth_challenge cha;
            if (!cha.parse(msg))
            {
              if (cha.protocol_version < PROTO_VER_MIN || cha.protocol_version >= PROTO_VER_MAX)
              {
                m_errstr.Set("server is incorrect protocol version");
                m_status = 1001;
                m_netcon->Kill();
                return 0;
              }

              mpb_client_auth_user repl;
              repl.username=m_user.Get();
              repl.client_version=PROTO_VER_CUR; // client version number

              m_connection_keepalive=(cha.server_caps>>8)&0xff;
              m_server_video_supported=(cha.server_caps&2)!=0;
              m_server_video_max_tier=(cha.server_caps>>2)&7;

//              printf("Got keepalive of %d\n",m_connection_keepalive);

              if (cha.license_agreement)
              {
                m_netcon->SetKeepAlive(45);
                if (LicenseAgreementCallback && LicenseAgreementCallback(LicenseAgreement_User,cha.license_agreement))
                {
                  repl.client_caps|=1;
                }
              }
              m_netcon->SetKeepAlive(m_connection_keepalive);

              WDL_SHA1 tmp;
              tmp.add(m_user.Get(),strlen(m_user.Get()));
              tmp.add(":",1);
              tmp.add(m_pass.Get(),strlen(m_pass.Get()));
              tmp.result(repl.passhash);

              tmp.reset(); // new auth method is SHA1(SHA1(user:pass)+challenge)
              tmp.add(repl.passhash,sizeof(repl.passhash));
              tmp.add(cha.challenge,sizeof(cha.challenge));
              tmp.result(repl.passhash);               

              m_netcon->Send(repl.build());

              m_in_auth=1;
            }
          }
        break;
        case MESSAGE_SERVER_AUTH_REPLY:
          {
            mpb_server_auth_reply ar;
            if (!ar.parse(msg))
            {
              if (ar.flag) // send our channel information
              {
                if (!m_max_localch)
                {
                  // went from lobby to room, normalize channel indices (in case the user deleted channels in the lobby)
                  for (int x = 0; x < m_locchannels.GetSize(); x ++)
                    m_locchannels.Get(x)->channel_idx = x;
                }
                NotifyServerOfChannelChange();
                m_status=2;
                m_in_auth=0;
                m_max_localch=ar.maxchan;
                if (ar.errmsg)
                  m_user.Set(ar.errmsg); // server gave us an updated name
              }
              else 
              {
                if (ar.errmsg)
                {
                    m_errstr.Set(ar.errmsg);
                }
                m_status = 1001;
                m_netcon->Kill();
              }
            }
          }
        break;
        case MESSAGE_SERVER_CONFIG_CHANGE_NOTIFY:
          {
            mpb_server_config_change_notify ccn;
            if (!ccn.parse(msg))
            {
              updateBPMinfo(ccn.beats_minute,ccn.beats_interval);
              m_audio_enable=1;
            }
          }

        break;
        case MESSAGE_SERVER_USERINFO_CHANGE_NOTIFY:
          {
            mpb_server_userinfo_change_notify ucn;
            if (!ucn.parse(msg))
            {
              WDL_MutexLock lock(&m_remotechannel_rd_mutex);
              int offs=0;
              int a=0, cid=0, p=0,f=0;
              short v=0;
              const char *un=0,*chn=0;
              while ((offs=ucn.parse_get_rec(offs,&a,&cid,&v,&p,&f,&un,&chn))>0)
              {
                if (!un) un="";
                if (!chn) chn="";

                m_userinfochange=1;

                int x;
                // todo: per-user autosubscribe option, or callback
                // todo: have volume/pan settings here go into defaults for the channel. or not, kinda think it's pointless
                if (cid >= 0 && cid < MAX_USER_CHANNELS)
                {
                  m_users_cs.Enter();
                  RemoteUser *theuser;
                  for (x = 0; x < m_remoteusers.GetSize() && strcmp((theuser=m_remoteusers.Get(x))->name.Get(),un); x ++);

    //              char buf[512];
  //                sprintf(buf,"user %s, channel %d \"%s\": %s v:%d.%ddB p:%d flag=%d\n",un,cid,chn,a?"active":"inactive",(int)v/10,abs((int)v)%10,p,f);
//                  OutputDebugString(buf);


                  if (a)
                  {
                    if (x == m_remoteusers.GetSize())
                    {
                      theuser=new RemoteUser;
                      theuser->name.Set(un);
                      m_remoteusers.Add(theuser);
                    }

                    if ((theuser->channels[cid].flags^f)&(2|4)) // if flags changed instamode, flush out the samples
                    {
                      // Voice chat -> interval: the flush empties this channel's queue
                      // while the user's other channels may hold an interval more.
                      theuser->channels[cid].rejoin_grid = ((theuser->channels[cid].flags&2) && !(f&(2|4))) ? 1 : 0;
                      theuser->channels[cid].hold_swaps = 0;
                      delete theuser->channels[cid].ds;
                      delete theuser->channels[cid].next_ds[0];
                      delete theuser->channels[cid].next_ds[1];
                      theuser->channels[cid].ds=0;
                      theuser->channels[cid].next_ds[0]=0;
                      theuser->channels[cid].next_ds[1]=0;
//                      OutputDebugString("channel flags changed, flushing sources\n");
                      // The video queued for the audio just flushed goes with it (both ways).
                      if (!(f & 0x10) && !(theuser->channels[cid].flags & 0x10))
                        resetVideoForModeChange(theuser->name.Get(), (f & 2) != 0);
                    }
                    theuser->channels[cid].flags = f;

                    if (!(theuser->channels[cid].flags&4))
                    {
                      theuser->channels[cid].ClearSessionInfo();
                    }

                    theuser->channels[cid].name.Set(chn);
                    theuser->chanpresentmask |= 1<<cid;


                    if (config_autosubscribe)
                    {
                      theuser->submask |= 1<<cid;
                      mpb_client_set_usermask su;
                      su.build_add_rec(un,theuser->submask);
                      m_netcon->Send(su.build());
                    }
                  }
                  else
                  {
                    if (x < m_remoteusers.GetSize())
                    {
                      theuser->channels[cid].ClearSessionInfo();

                      theuser->channels[cid].name.Set("");
                      theuser->chanpresentmask &= ~(1<<cid);
                      theuser->submask &= ~(1<<cid);

                      int chksolo=theuser->solomask == (1<<cid);
                      theuser->solomask &= ~(1<<cid);

                      delete theuser->channels[cid].ds;
                      delete theuser->channels[cid].next_ds[0];
                      delete theuser->channels[cid].next_ds[1];
                      theuser->channels[cid].ds=0;
                      theuser->channels[cid].next_ds[0]=0;
                      theuser->channels[cid].next_ds[1]=0;
                      theuser->channels[cid].rejoin_grid=0;
                      theuser->channels[cid].hold_swaps=0;
//                      OutputDebugString("channel flags changed, flushing sources2\n");

                      if (!theuser->chanpresentmask) // user no longer exists, it seems
                      {
                        chksolo=1;
                        // Reset any video sync state tied to this username so a future
                        // reconnect (or a different user reusing the slot) starts clean.
                        // Without this, prev_ds_guid / hold_count / synced lingered and
                        // caused spurious PREV matches and "video earlier than audio".
                        m_video_recv_cs.Enter();
                        for (int vi = 0; vi < m_video_streams.GetSize(); vi++) {
                          VideoRecvState *vs = m_video_streams.Get(vi);
                          if (vs && !strcmp(vs->stream_username, theuser->name.Get())) {
                            SYNCLOG("USER-LEAVE video state reset: key=%s wasSynced=%d lastSeq=%d",
                              vs->key, vs->synced ? 1 : 0, vs->last_played_sender_seq);
                            memset(vs->prev_ds_guid, 0, 16);
                            memset(vs->last_played_audio_guid, 0, 16);
                            vs->hold_count = 0;
                            vs->empty_count = 0;
                            vs->synced = false;
                            vs->last_played_sender_seq = -1;
                            vs->next.reset();
                            vs->pending.reset();
                            vs->accumulating.reset();
                            for (int a = 0; a < 2; a++) vs->awaiting[a].reset();
                            vs->awaiting_count = 0;
                          }
                        }
                        m_video_recv_cs.Leave();
                        releaseRawDownloads(theuser->name.Get()); // their END never comes
                        delete theuser;
                        m_remoteusers.Delete(x);
                      }

                      if (chksolo)
                      {
                        int i;
                        for (i = 0; i < m_remoteusers.GetSize() && !m_remoteusers.Get(i)->solomask; i ++);

                        if (i < m_remoteusers.GetSize()) m_issoloactive|=1;
                        else m_issoloactive&=~1;
                      }
                    }
                  }
                  m_users_cs.Leave();
                }
              }
            }
          }
        break;
        case MESSAGE_SERVER_DOWNLOAD_INTERVAL_BEGIN:
          {
            mpb_server_download_interval_begin dib;
            if (!dib.parse(msg) && dib.username)
            {
              int x;
              RemoteUser *theuser;
              for (x = 0; x < m_remoteusers.GetSize() && strcmp((theuser=m_remoteusers.Get(x))->name.Get(),dib.username); x ++);
              if (x < m_remoteusers.GetSize() && dib.chidx >= 0 && dib.chidx < MAX_USER_CHANNELS)
              {              
                //printf("Getting interval for %s, channel %d\n",dib.username,dib.chidx);
                if (!memcmp(dib.guid,zero_guid,sizeof(zero_guid)))
                {
                  if (!(theuser->channels[dib.chidx].flags&4) && !(theuser->channels[dib.chidx].flags&2))
                  {
                    m_users_cs.Enter();
                    int useidx=!!theuser->channels[dib.chidx].next_ds[0];
                    DecodeState *tmp=theuser->channels[dib.chidx].next_ds[useidx];
                    theuser->channels[dib.chidx].next_ds[useidx]=0;
                    m_users_cs.Leave();
                    delete tmp;
//                    OutputDebugString("added silence to channel\n");
                  }
                  //else OutputDebugString("woulda added silence to channel\n");
                }
                else if (dib.fourcc && dib.fourcc != NJ_ENCODER_FMT_TYPE && (RawData_Callback || VideoFrameReady_Callback)) // raw data channel
                {
                  if (config_debug_level>1) printf("RECV RAW BEGIN %s fourcc=%08x\n",guidtostr_tmp(dib.guid),dib.fourcc);
                  RawDataDownloadTracker *tracker = new RawDataDownloadTracker;
                  memcpy(tracker->guid, dib.guid, 16);
                  tracker->fourcc = dib.fourcc;
                  lstrcpyn_safe(tracker->username, dib.username, sizeof(tracker->username));
                  tracker->chidx = dib.chidx;
                  tracker->archive_fp = NULL;
                  if (config_savelocalaudio>0 && config_savevideo>0)
                  {
                    // Session archive with video: the download as received, next to the audio .OGG
                    // files. Opened at BEGIN like RemoteDownload, so it holds the whole interval.
                    WDL_String s;
                    makeFilenameFromGuid(&s,tracker->guid);
                    // All 4 fourcc chars ("H264"): type_to_string keeps only 3 (OGGv -> OGG).
                    char ext[5] = { (char)(dib.fourcc & 0xff), (char)((dib.fourcc >> 8) & 0xff),
                                    (char)((dib.fourcc >> 16) & 0xff), (char)((dib.fourcc >> 24) & 0xff), 0 };
                    for (int e = 0; e < 4; e++) if (!isalnum((unsigned char)ext[e])) ext[e] = '_';
                    s.Append(".");
                    s.Append(ext);
                    tracker->archive_fp=fopenUTF8(s.Get(),"wb");
                    char guidstr[64], uname[256], *p;
                    guidtostr(dib.guid,guidstr);
                    lstrcpyn_safe(p=uname,dib.username,sizeof(uname));
                    while (*p) { if (*p == '\"') *p = '\''; p++; }
                    writeLog("video %s \"%s\" %d\n",guidstr,uname,dib.chidx);
                  }
                  m_rawdata_downloads.Add(tracker);

                  // Find or create per-user video stream state
                  m_video_recv_cs.Enter();
                  VideoRecvState *vs = findOrCreateVideoStream(dib.username, dib.chidx);
                  // Stop appending if still active (previous download didn't get END)
                  if (vs->append_active) {
                    VideoRecvBuffer &target = vs->append_to_pending ? vs->pending : vs->append_to_next ? vs->next : vs->playing;
                    target.total_frames = target.frameCount;
                    vs->expected_frames = target.frameCount;
                    vs->append_active = false;
                    memset(vs->append_guid, 0, 16);
                  }
                  // A new BEGIN while `next` still holds the previous interval: two BEGINs
                  // reached us before a swap. That happens when our network stalls and queued
                  // intervals arrive together, or when the sender's boundary sits within a few
                  // ms of our swap and jitter puts one BEGIN after a swap and the next before
                  // the following one — not only when the sender runs ahead (a camera toggled
                  // off and on). With the sync marker's audio GUID, `next` waits for its audio
                  // like video whose audio is queued (awaiting): the swap plays it when that
                  // audio plays, or drops it (AWAIT-DROP) if its audio already went. Without a
                  // GUID there is nothing to match, so it is discarded as before.
                  if (vs->next.active) {
                    bool hasGuid = false;
                    for (int gi = 0; gi < 16 && !hasGuid; gi++) hasGuid = vs->next.audio_guid[gi] != 0;
                    if (hasGuid && vs->next.frameCount >= 1) {
                      if (vs->awaiting_count == 2) {
                        SYNCLOG("video AWAIT-DROP: key=%s vidSeq=%d (awaiting full)",
                          vs->key, vs->awaiting[0].sender_seq);
                        vs->awaiting[0].reset();
                        vs->awaiting[0].copyFrom(vs->awaiting[1]);
                        vs->awaiting[1].reset();
                        vs->awaiting_count = 1;
                      }
                      VideoRecvBuffer &slot = vs->awaiting[vs->awaiting_count++];
                      slot.reset();
                      slot.copyFrom(vs->next);
                      // Tagged: wait for its own audio (the marker's interval + 1) by number, so
                      // an audio interval skipped meanwhile can't pair it with the wrong audio.
                      unsigned int mi;
                      if (intervalGuidTag(slot.audio_guid, &mi)) slot.own_interval = (int)(mi + 1);
                      SYNCLOG("video BURST: next waits for its audio vidSeq=%d fr=%d vid=%02x%02x own=%d",
                        vs->next.sender_seq, vs->next.frameCount, vs->next.audio_guid[0], vs->next.audio_guid[1], slot.own_interval);
                    } else {
                      SYNCLOG("video BURST: discarding next seq=%d fr=%d", vs->next.interval_seq, vs->next.frameCount);
                    }
                    vs->next.reset();
                  }
                  vs->accumulating.reset();
                  vs->accumulating.fourcc = dib.fourcc;
                  vs->accumulating.chidx = dib.chidx;
                  lstrcpyn_safe(vs->accumulating.username, dib.username, sizeof(vs->accumulating.username));
                  memcpy(vs->accumulating.guid, dib.guid, 16);
                  vs->accumulating.active = true;
                  vs->accumulating.interval_seq = m_sync_interval_cnt;
                  vs->live_frame_idx = 0; // reset per-interval live counter (voice-chat frame-on-arrival)
                  SYNCLOG("video BEGIN: key=%s interval=%d seq=%d next.active=%d", vs->key, m_sync_interval_cnt, vs->accumulating.interval_seq, vs->next.active ? 1 : 0);
                  m_video_recv_cs.Leave();

                  if (RawData_Callback)
                    RawData_Callback(RawData_User, 0, dib.guid, dib.fourcc, dib.username, dib.chidx, NULL, 0);
                }
                else if (dib.fourcc) // download coming (audio/OGGv)
                {
                  if (config_debug_level>1) printf("RECV BLOCK %s\n",guidtostr_tmp(dib.guid));
                  RemoteDownload *ds=new RemoteDownload;
                  memcpy(ds->guid,dib.guid,sizeof(ds->guid));
                  ds->Open(this,dib.fourcc,!!(theuser->channels[dib.chidx].flags&4));

                  ds->playtime=(theuser->channels[dib.chidx].flags&2)?LIVE_PREBUFFER:config_play_prebuffer;
                  ds->chidx=dib.chidx;
                  ds->username.Set(dib.username);

                  m_downloads.Add(ds);
                }
                else if (!(theuser->channels[dib.chidx].flags&4))
                {
//                  OutputDebugString("added free-guid to channel\n");
                  DecodeState *tmp=start_decode(dib.guid, theuser->channels[dib.chidx].flags, 0, NULL);
                  m_users_cs.Enter();
                  int useidx=!!theuser->channels[dib.chidx].next_ds[0];
                  DecodeState *t2=theuser->channels[dib.chidx].next_ds[useidx];
                  theuser->channels[dib.chidx].next_ds[useidx]=tmp;
                  m_users_cs.Leave();
                  delete t2;
                }

              }
            }
          }
        break;
        case MESSAGE_SERVER_DOWNLOAD_INTERVAL_WRITE:
          {
            mpb_server_download_interval_write diw;
            if (!diw.parse(msg))
            {
              // Check raw data downloads first
              bool handledAsRaw = false;
              if (RawData_Callback || VideoFrameReady_Callback)
              {
                for (int ri = 0; ri < m_rawdata_downloads.GetSize(); ri++)
                {
                  RawDataDownloadTracker *tracker = m_rawdata_downloads.Get(ri);
                  if (tracker && !memcmp(tracker->guid, diw.guid, 16))
                  {
                    if (tracker->archive_fp && diw.audio_data_len > 0 && diw.audio_data)
                      fwrite(diw.audio_data, 1, diw.audio_data_len, tracker->archive_fp);
                    // Accumulate video frame into per-user stream state
                    if (diw.audio_data_len > 0 && diw.audio_data)
                    {
                      m_video_recv_cs.Enter();
                      VideoRecvState *vs = findVideoStreamByGUID(diw.guid);
                      if (!vs) vs = findOrCreateVideoStream(tracker->username, tracker->chidx);
                      bool appending = vs->append_active &&
                                       !memcmp(vs->append_guid, diw.guid, 16);

                      // Voice-chat (live) video: if the SENDER's audio channel is in
                      // NINJAM voice-chat mode (flags&2), its audio streams continuously
                      // with LIVE_PREBUFFER (~16ms) instead of the 1-interval delay. The
                      // video frames also stream over the wire in real time (QueueVideoFrame
                      // sends each frame immediately), so the normal accumulate+SWAP path
                      // just adds a needless ~1-interval delay and desyncs it from the audio.
                      // Mirror the audio: deliver each video frame the moment it arrives.
                      // Detect via the user's non-video channel flags (skip 0x10 video-only).
                      bool userIsLive = false;
                      for (int lui = 0; lui < m_remoteusers.GetSize(); lui++) {
                        RemoteUser *lru = m_remoteusers.Get(lui);
                        if (!lru || strcmp(lru->name.Get(), tracker->username)) continue;
                        for (int lci = 0; lci < MAX_USER_CHANNELS; lci++) {
                          if (!(lru->channels[lci].flags & 0x10) && (lru->channels[lci].flags & 2)) { userIsLive = true; break; }
                        }
                        break;
                      }

                      // Route WRITE by guid to the correct buffer. Prevents tail WRITEs
                      // of previous downloads from polluting accumulating or triggering
                      // startPlaying with stale data.
                      VideoRecvBuffer *target = NULL;
                      bool targetIsAccumulating = false;
                      if (appending) {
                        if (vs->append_to_pending) target = &vs->pending;
                        else if (vs->append_to_next) target = &vs->next;
                        else target = &vs->playing;
                      } else if (vs->playing.active && !memcmp(vs->playing.guid, diw.guid, 16)) {
                        // Late WRITE for the currently playing interval — append as late frame.
                        target = &vs->playing;
                        memcpy(vs->append_guid, diw.guid, 16);
                        vs->append_active = true;
                        vs->append_to_next = false;
                        vs->append_to_pending = false;
                      } else if (vs->pending.active && !memcmp(vs->pending.guid, diw.guid, 16)) {
                        // Late WRITE for an interval matched at last SWAP, held in pending.
                        target = &vs->pending;
                        memcpy(vs->append_guid, diw.guid, 16);
                        vs->append_active = true;
                        vs->append_to_next = false;
                        vs->append_to_pending = true;
                      } else {
                        // Late WRITE for an interval waiting for its queued audio. Checked
                        // before accumulating, which keeps that interval's guid after
                        // startPlaying moved its data on.
                        for (int a = 0; a < vs->awaiting_count && !target; a++)
                          if (!memcmp(vs->awaiting[a].guid, diw.guid, 16)) target = &vs->awaiting[a];
                        if (!target && vs->accumulating.active && !memcmp(vs->accumulating.guid, diw.guid, 16)) {
                          target = &vs->accumulating;
                          targetIsAccumulating = true;
                        }
                      }
                      // else: unknown/stale download — drop WRITE

                      if (target) {
                        // Multi-write reassembly: each logical frame on the wire is prefixed
                        // with a 4-byte big-endian length so the receiver can identify frame
                        // boundaries even when the sender's MAX_ENC_BLOCKSIZE chunker splits a
                        // big frame (e.g. iOS 26 H.264 IDRs ≥9KB) across multiple WRITEs.
                        // We only finalize (`frameCount++`) once the full frame arrives.
                        // The 4-byte prefix is kept inside target->data; the dispatch path at
                        // ~line 926 strips +4 bytes when handing the frame to the application.
                        int writeLeft = diw.audio_data_len;
                        const unsigned char *writePtr = (const unsigned char *)diw.audio_data;

                        if (target->pending_remaining == 0) {
                          // Starting a new frame: read 4B length prefix from start of WRITE.
                          // Chunker preserves a single frame per item, so the prefix never
                          // gets split across WRITEs.
                          if (writeLeft >= 4) {
                            unsigned int bodyLen = ((unsigned int)writePtr[0] << 24) |
                                                   ((unsigned int)writePtr[1] << 16) |
                                                   ((unsigned int)writePtr[2] << 8) |
                                                   (unsigned int)writePtr[3];
                            target->frameOffsets.Resize(target->frameCount + 1, false);
                            target->frameOffsets.Get()[target->frameCount] = target->data.GetSize();
                            target->pending_remaining = 4 + (int)bodyLen;
                          }
                        }

                        if (target->pending_remaining > 0) {
                          int take = (writeLeft < target->pending_remaining) ? writeLeft : target->pending_remaining;
                          int curSize = target->data.GetSize();
                          target->data.Resize(curSize + take, false);
                          memcpy((char*)target->data.Get() + curSize, writePtr, take);
                          target->pending_remaining -= take;

                          if (target->pending_remaining == 0) {
                            // Frame complete — increment frameCount and run per-frame logic.
                            target->frameCount++;
                            int fc = target->frameCount;
                            int frameStart = target->frameOffsets.Get()[fc - 1];
                            int frameSize = target->data.GetSize() - frameStart;

                            if (userIsLive) {
                              // Live: enqueue the frame into the delay line instead of
                              // delivering immediately. The video streams over the wire in
                              // real time, but NINJAM voice-chat audio holds a ~0.75s jitter
                              // buffer (srate*3/4, mixInChannel), so real-time video would run
                              // ~0.75s ahead. Hold each frame VIDEO_LIVE_DELAY_MS; the pump
                              // (audio thread) releases it in sync with the audio. Keeps
                              // frame-on-arrival smoothness (no interval quantization) and
                              // never enters the SWAP/pump-from-playing path. live_frame_idx
                              // runs 0..N within the interval (reset on BEGIN): 0=marker,
                              // 1=SPS/PPS, 2=IDR, 3+=P. Each frame has a 4B length prefix (+4).
                              if (frameSize > 4) {
                                LiveDelayFrame *df = new LiveDelayFrame;
                                df->deliver_at_ms = njc_now_ms() + VIDEO_LIVE_DELAY_MS;
                                df->fourcc = tracker->fourcc;
                                df->frame_idx = vs->live_frame_idx;
                                df->total_frames = vs->live_frame_idx + 1;
                                df->data.Resize(frameSize - 4, false);
                                memcpy(df->data.Get(), (char*)target->data.Get() + frameStart + 4, frameSize - 4);
                                vs->live_delay_q.Add(df);
                              }
                              vs->live_frame_idx++;
                              target->data.Resize(frameStart, false);
                              target->frameOffsets.Resize(fc - 1, false);
                              target->frameCount = fc - 1;
                            } else {
                            // Parse sync marker from first frame of accumulating buffer.
                            // Wire format: [4B prefix=20][4B swap_count][16B audio_guid] = 24 B.
                            // Legacy 4-byte swap-only marker: [4B prefix=4][4B swap] = 8 B.
                            if (targetIsAccumulating && fc == 1) {
                              const unsigned char *m = (const unsigned char *)target->data.Get() + frameStart;
                              if (frameSize == 24) {
                                memcpy(vs->accumulating.audio_guid, m + 8, 16);
                                unsigned int senderSwap = ((unsigned int)m[4] << 24) | ((unsigned int)m[5] << 16) | ((unsigned int)m[6] << 8) | m[7];
                                vs->accumulating.sender_seq = (int)senderSwap;
                                SYNCLOG("RECV video marker: key=%s senderSwap=%u audioGuid=%02x%02x localSwap=%d",
                                  vs->key, senderSwap, m[8], m[9], m_sync_interval_cnt);
                              } else if (frameSize == 8) {
                                memset(vs->accumulating.audio_guid, 0, 16);
                                unsigned int senderSwap = ((unsigned int)m[4] << 24) | ((unsigned int)m[5] << 16) | ((unsigned int)m[6] << 8) | m[7];
                                vs->accumulating.sender_seq = (int)senderSwap;
                              }
                            }

                            // Mid-download startPlaying (only for fresh accumulating data).
                            if (targetIsAccumulating && !vs->append_active && fc >= 1 && !vs->next.active) {
                              SYNCLOG(" video startPlaying: key=%s frames=%d\n", vs->key, fc);
                              vs->next.copyFrom(vs->accumulating);
                              memcpy(vs->append_guid, vs->accumulating.guid, 16);
                              vs->append_active = true;
                              vs->append_to_next = true;
                              vs->append_to_pending = false;
                              vs->accumulating.data.Resize(0);
                              vs->accumulating.frameOffsets.Resize(0);
                              vs->accumulating.frameCount = 0;
                              vs->accumulating.pending_remaining = 0;
                            }
                            } // end else (normal accumulate+SWAP; live handled above)
                          }
                        }
                      }

                      m_video_recv_cs.Leave();
                    }
                    if (diw.flags & 1) // end
                    {
                      m_video_recv_cs.Enter();
                      VideoRecvState *vs = findVideoStreamByGUID(diw.guid);
                      if (vs) {
                        bool wasAppending = vs->append_active &&
                                            !memcmp(vs->append_guid, diw.guid, 16);
                        bool isAwaiting = false;
                        for (int a = 0; a < vs->awaiting_count; a++)
                          if (!memcmp(vs->awaiting[a].guid, diw.guid, 16)) {
                            isAwaiting = true;
                            vs->awaiting[a].total_frames = vs->awaiting[a].frameCount;
                            vs->expected_frames = vs->awaiting[a].frameCount;
                          }
                        if (isAwaiting) {
                          // complete; it stays in awaiting until its audio plays
                        } else if (wasAppending) {
                          VideoRecvBuffer &target = vs->append_to_pending ? vs->pending : vs->append_to_next ? vs->next : vs->playing;
                          target.total_frames = target.frameCount;
                          vs->expected_frames = target.frameCount;
                          vs->append_active = false;
                          memset(vs->append_guid, 0, 16);
                        } else {
                          if (vs->accumulating.frameCount > 1) {
                            vs->expected_frames = vs->accumulating.frameCount;
                            vs->next.reset();
                            vs->next.copyFrom(vs->accumulating);
                            vs->next.total_frames = vs->next.frameCount;
                          }
                          vs->accumulating.reset();
                        }
                      }
                      m_video_recv_cs.Leave();
                      if (tracker->archive_fp) fclose(tracker->archive_fp);
                      delete tracker;
                      m_rawdata_downloads.Delete(ri);
                    }
                    handledAsRaw = true;
                    break;
                  }
                }
              }

              if (!handledAsRaw)
              {
              time_t now;
              time(&now);
              int x;
              for (x = 0; x < m_downloads.GetSize(); x ++)
              {
                RemoteDownload *ds=m_downloads.Get(x);
                if (ds)
                {
                  if (!memcmp(ds->guid,diw.guid,sizeof(ds->guid)))
                  {
                    if (config_debug_level>1) printf("RECV BLOCK DATA %s%s %d bytes\n",guidtostr_tmp(diw.guid),diw.flags&1?":end":"",diw.audio_data_len);

                    ds->last_time=now;
                    if (diw.audio_data_len > 0 && diw.audio_data)
                    {
                      ds->Write(diw.audio_data,diw.audio_data_len);
                    }
                    if (diw.flags & 1)
                    {
                      delete ds;
                      m_downloads.Delete(x);
                    }
                    break;
                  }

                  if (now - ds->last_time > DOWNLOAD_TIMEOUT)
                  {
                    ds->chidx=-1;
                    delete ds;
                    m_downloads.Delete(x--);
                  }
                }
              }
              } // if (!handledAsRaw)
            }
          }
        break;
        case MESSAGE_CHAT_MESSAGE:
          if (ChatMessage_Callback)
          {
            mpb_chat_message foo;
            if (!foo.parse(msg))
            {
              if (foo.parms[0] && !strcmp(foo.parms[0],"SESSION"))
              {
                if (foo.parms[1] && foo.parms[2] && foo.parms[3] && foo.parms[4])
                {
                  int x;
                  RemoteUser *theuser;
                  for (x = 0; x < m_remoteusers.GetSize() && strcmp((theuser=m_remoteusers.Get(x))->name.Get(),foo.parms[1]); x ++);
                  int chanidx=atoi(foo.parms[3]);
                  if (x < m_remoteusers.GetSize() && chanidx >= 0 && chanidx < MAX_USER_CHANNELS && 
                      ((theuser->submask & theuser->chanpresentmask) & (1<<chanidx)) && // only update if subscribed
                      (theuser->channels[chanidx].flags&4))
                  {
                    unsigned char guid[16];
                    if (strtoguid(foo.parms[2],guid))
                    {
                      const char *p=foo.parms[4];
                      double st=atof(p);
                      while (*p != ' ' && *p) p++;
                      while (*p == ' ') p++;
                      if (*p) 
                      {
                        double len=atof(p);

                        //char buf[512];
                        //sprintf(buf,"AddSessionInfo len=%.10f (@44k=%.10f)\n",len,len*44100.0);
                        //OutputDebugString(buf);

                        // add to this channel's session list
                        theuser->channels[chanidx].AddSessionInfo(guid,st,len);
                        theuser->last_session_pos=st+len;
                        theuser->last_session_pos_updtime=time(NULL);

                        char guidstr[64];
                        guidtostr(guid,guidstr);
                        writeLog("sessionlog %s \"%s\" %d \"%s\" %.10f %.10f\n",guidstr,theuser->name.Get(),chanidx,theuser->channels[chanidx].name.Get(),st,len);
                      }
                    }
                  }
                }               
              }
              else 
              {
                if (m_logFile && foo.parms[0])
                {
                  char buf[1024];
                  buf[0]=0;
                  for (int x=0;x<3 && foo.parms[x];x++)
                  {
                    const char *rd = foo.parms[x];
                    const int f=getConfigStringQuoteChar(rd);
                    if (f == ' ') snprintf_append(buf,sizeof(buf)," %s",rd);
                    else if (f) snprintf_append(buf,sizeof(buf)," %c%s%c",f,rd,f);
                    else
                    {
                      char *p = buf+strlen(buf);
                      snprintf_append(buf,sizeof(buf)," `%s`",rd);
                      if (*p) p++; // skip space

                      // filter out any backticks
                      if (*p == '`')
                        while (*++p) if (*p == '`' && p[1]) *p = '_';
                    }
                  }
                  char *p = buf;
                  while (*p)
                  {
                    if (*p == '\r' || *p == '\n') *p = ' ';
                    p++;
                  }
                  writeLog("chat%s\n",buf);
                }
                ChatMessage_Callback(ChatMessage_User,this,foo.parms,sizeof(foo.parms)/sizeof(foo.parms[0]));
              }
            }
          }
        break;
        default:
          //printf("Got unknown message %02X\n",msg->get_type());
        break;
      }

      msg->releaseRef();
    }
  }

#ifndef NJCLIENT_NO_XMIT_SUPPORT
  int u;
  for (u = 0; u < m_locchannels.GetSize(); u ++)
  {
    Local_Channel *lc=m_locchannels.Get(u);
    // Skip video-only channels — they use raw data transport, not the audio pipeline
    if (lc->flags & 0x10) continue;
    WDL_HeapBuf *p=0;
    int block_nch=1;

#if 0
    {
      char buf[512];
      int sz=0;
      int x;
      lc->m_bq.m_cs.Enter();
      for (x = 0; x < lc->m_bq.m_samplequeue.GetSize(); x += 2)
      {
        WDL_HeapBuf *p=lc->m_bq.m_samplequeue.Get(x);
        if (p && p != (WDL_HeapBuf*)-1)
          sz+=p->GetSize();
      }
      lc->m_bq.m_cs.Leave();
      sprintf(buf,"bq size=%d\n",sz); 
      if (sz) OutputDebugString(buf);
    }
#endif
    
    double blockstarttime=0.0;
    while (!lc->m_bq.GetBlock(&p,&block_nch,&blockstarttime))
    {
      wantsleep=0;
      if (lc->channel_idx >= m_max_localch)
      {
        if (p && p != (WDL_HeapBuf*)-1)
          lc->m_bq.DisposeBlock(p);
        p=0;
        continue;
      }

      if (p == (WDL_HeapBuf*)-1)
      {
        // context 
        lc->m_curwritefile_starttime = (lc->flags&4)?blockstarttime:-1.0;
        lc->m_curwritefile_writelen=0.0;

        mpb_client_upload_interval_begin cuib;
        cuib.chidx=lc->channel_idx;
        memset(cuib.guid,0,sizeof(cuib.guid));
        memset(lc->m_curwritefile.guid,0,sizeof(lc->m_curwritefile.guid));
        cuib.fourcc=0;
        cuib.estsize=0;
        m_netcon->Send(cuib.build());
        p=0;
      }
      else if (p)
      {
        // encode data
        if (!lc->m_enc)
        {
          lc->m_enc = CreateNJEncoder(m_srate,lc->m_enc_nch_used=block_nch,lc->m_enc_bitrate_used = lc->bitrate+(block_nch>1?lc->bitrate/3:0),WDL_RNG_int32());
        }

        if (lc->m_need_header)
        {
          lc->m_need_header=false;
          {
            WDL_RNG_bytes(lc->m_curwritefile.guid,sizeof(lc->m_curwritefile.guid));
            bool tagGuid = !(lc->flags&(2|4));
#ifdef NINJAMCORE_TEST_HOOKS
            if (m_test_untagged_guids) tagGuid = false;
#endif
            if (tagGuid) makeIntervalGuid(lc->m_curwritefile.guid,(unsigned int)(long long)blockstarttime,lc->channel_idx);
            char guidstr[64];
            guidtostr(lc->m_curwritefile.guid,guidstr);
            if (!(lc->flags&4)) writeLog("local %s %d%s\n",guidstr,lc->channel_idx,(lc->flags&2)?"v":"");
            if (config_savelocalaudio>0) 
            {
              lc->m_curwritefile.Open(this,NJ_ENCODER_FMT_TYPE,false);
              if (lc->m_wavewritefile) delete lc->m_wavewritefile;
              lc->m_wavewritefile=0;
              if (config_savelocalaudio>1)
              {
                WDL_String fn;

                fn.Set(m_workdir.Get());
              #ifdef _WIN32
                char tmp[3]={guidstr[0],'\\',0};
              #else
                char tmp[3]={guidstr[0],'/',0};
              #endif
                fn.Append(tmp);
                fn.Append(guidstr);
                fn.Append(".wav");

                lc->m_wavewritefile=new WaveWriter(fn.Get(),24,block_nch,m_srate);
              }
            }

            mpb_client_upload_interval_begin cuib;
            cuib.chidx=lc->channel_idx;
            memcpy(cuib.guid,lc->m_curwritefile.guid,sizeof(cuib.guid));
            cuib.fourcc=NJ_ENCODER_FMT_TYPE;
            cuib.estsize=0;
            delete lc->m_enc_header_needsend;
            lc->m_enc_header_needsend=cuib.build();
          }
        }

        if (lc->m_enc)
        {        
          {
            int sz=p->GetSize()/sizeof(float);
            if (block_nch>1)  sz/=2;

            if (lc->m_wavewritefile)
            {
              float *ps[2]={(float *)p->Get(),0};
              if (block_nch>1) ps[1]=ps[0]+sz;
              else ps[1]=ps[0]; 

              lc->m_wavewritefile->WriteFloatsNI(ps,0,sz,2);
            }

            lc->m_enc->Encode((float*)p->Get(),sz,1,block_nch>1 ? sz:0);
            lc->m_curwritefile_writelen+=sz;
          }

          int s;
          while ((s=lc->m_enc->Available())>=
            ((lc->m_enc_header_needsend?(lc->flags&2)?LIVE_ENC_BLOCKSIZE1:MIN_ENC_BLOCKSIZE*4:(lc->flags&2)?LIVE_ENC_BLOCKSIZE2:MIN_ENC_BLOCKSIZE))
            )
          {
            if (s > MAX_ENC_BLOCKSIZE) s=MAX_ENC_BLOCKSIZE;

            {
              mpb_client_upload_interval_write wh;
              memcpy(wh.guid,lc->m_curwritefile.guid,sizeof(lc->m_curwritefile.guid));
              wh.flags=0;
              wh.audio_data=lc->m_enc->Get();
              wh.audio_data_len=s;
              lc->m_curwritefile.Write(wh.audio_data,wh.audio_data_len);

              if (lc->m_enc_header_needsend)
              {
                if (config_debug_level>1)
                {
                  mpb_client_upload_interval_begin dib;
                  dib.parse(lc->m_enc_header_needsend);
                  if (config_debug_level>1) printf("SEND BLOCK HEADER %s\n",guidtostr_tmp(dib.guid));
                }
                m_netcon->Send(lc->m_enc_header_needsend);
                lc->m_enc_header_needsend=0;
              }

              if (config_debug_level>1) printf("SEND BLOCK %s%s %d bytes\n",guidtostr_tmp(wh.guid),wh.flags&1?"end":"",wh.audio_data_len);

              m_netcon->Send(wh.build());
            }

            lc->m_enc->Advance(s);
          }
          lc->m_enc->Compact();
        }
        lc->m_bq.DisposeBlock(p);
        p=0;
      }
      else
      {
        if (lc->m_enc)
        {
          // finish any encoding
          lc->m_enc->Encode(NULL,0);

          // send any final message, with the last one with a flag 
          // saying "we're done"
          do
          {
            mpb_client_upload_interval_write wh;
            int l=lc->m_enc->Available();
            if (l>MAX_ENC_BLOCKSIZE) l=MAX_ENC_BLOCKSIZE;

            memcpy(wh.guid,lc->m_curwritefile.guid,sizeof(wh.guid));
            wh.audio_data=lc->m_enc->Get();
            wh.audio_data_len=l;

            lc->m_curwritefile.Write(wh.audio_data,wh.audio_data_len);

            lc->m_enc->Advance(l);
            wh.flags=lc->m_enc->Available()>0 ? 0 : 1;

            if (lc->m_enc_header_needsend)
            {
              if (config_debug_level>1)
              {
                mpb_client_upload_interval_begin dib;
                dib.parse(lc->m_enc_header_needsend);
                printf("SEND BLOCK HEADER %s\n",guidtostr_tmp(dib.guid));
              }
              m_netcon->Send(lc->m_enc_header_needsend);
              lc->m_enc_header_needsend=0;
            }

            if (config_debug_level>1) printf("SEND BLOCK %s%s %d bytes\n",guidtostr_tmp(wh.guid),wh.flags&1?"end":"",wh.audio_data_len);
            m_netcon->Send(wh.build());
          }
          while (lc->m_enc->Available()>0);
          lc->m_enc->Compact(); // free any memory left

          if (lc->flags&4)
          {
            if (lc->m_curwritefile_writelen > 0.2*m_srate && lc->m_curwritefile_starttime > -1.0 && lc->m_curwritefile_writelen < SESSION_CHUNK_SIZE*2.0*m_srate)
            {
              char guidstr[64],idxstr[64],offslenstr[128];
              guidtostr(lc->m_curwritefile.guid,guidstr);
              snprintf(idxstr,sizeof(idxstr), "%d",lc->channel_idx);
              snprintf(offslenstr,sizeof(offslenstr),"%.10f %.10f",lc->m_curwritefile_starttime,lc->m_curwritefile_writelen/(double)m_srate);
              // send "SESSION" chat message

    //          char buf[512];
  //            sprintf(buf,"SESSION %s %d %f %f\n",guidstr,u,lc->m_curwritefile_starttime,lc->m_curwritefile_writelen/(double)m_srate);
//              OutputDebugString(buf);

              char tmp[1024];
              lstrcpyn_safe(tmp,lc->name.Get(),sizeof(tmp));
              char *p=tmp;
              while (*p) { if (*p == '\"') *p = '\''; p++; }

              writeLog("localsessionlog %s \"%s\" %d \"%s\" %.10f %.10f\n",guidstr,"local",lc->channel_idx,tmp,lc->m_curwritefile_starttime,lc->m_curwritefile_writelen/(double)m_srate);

              ChatMessage_Send("SESSION",guidstr,idxstr,offslenstr);
            }
          }

          //delete m_enc;
        //  m_enc=0;
          if (lc->m_enc_nch_used != ((lc->src_channel&1024)?2:1))
          {
            delete lc->m_enc;
            lc->m_enc=0;
          }
          else
            lc->m_enc->reinit();

        }

        if (lc->m_enc && lc->bitrate != lc->m_enc_bitrate_used)
        {
          delete lc->m_enc;
          lc->m_enc=0;
        }
        lc->m_need_header=true;
        lc->m_curwritefile_writelen=0.0;

        // end the last encode
      }
    }
  }
#endif

  // Drain raw data send queue (only once logged in: see RawDataSendBegin)
  if (m_netcon && GetStatus() == NJC_STATUS_OK)
  {
    m_rawdata_sendq_cs.Enter();
    while (m_rawdata_sendq.GetSize())
    {
      RawDataQueueItem *item = m_rawdata_sendq.Get(0);
      m_rawdata_sendq.Delete(0);
      m_rawdata_sendq_cs.Leave();

      if (item->type == 0) // begin
      {
        mpb_client_upload_interval_begin cuib;
        memcpy(cuib.guid, item->guid, 16);
        cuib.fourcc = item->fourcc;
        cuib.chidx = item->chidx;
        cuib.estsize = item->estsize;
        m_netcon->Send(cuib.build());
      }
      else // data/end
      {
        int remaining = item->data.GetSize();
        const unsigned char *ptr = (const unsigned char *)item->data.Get();
        if (remaining == 0)
        {
          // End marker with no data
          mpb_client_upload_interval_write wh;
          memcpy(wh.guid, item->guid, 16);
          wh.flags = item->flags;
          wh.audio_data = NULL;
          wh.audio_data_len = 0;
          m_netcon->Send(wh.build());
        }
        else
        {
          while (remaining > 0)
          {
            int chunk = remaining;
            if (chunk > MAX_ENC_BLOCKSIZE) chunk = MAX_ENC_BLOCKSIZE;

            mpb_client_upload_interval_write wh;
            memcpy(wh.guid, item->guid, 16);
            wh.audio_data = ptr;
            wh.audio_data_len = chunk;
            remaining -= chunk;
            ptr += chunk;
            wh.flags = (remaining <= 0 && (item->flags & 1)) ? 1 : 0;
            m_netcon->Send(wh.build());
          }
        }
      }

      delete item;
      m_rawdata_sendq_cs.Enter();
    }
    m_rawdata_sendq_cs.Leave();
  }

  return wantsleep;

}


void NJClient::RawDataSendBegin(unsigned char outGuid[16], unsigned int fourcc, int chidx, int estsize)
{
  WDL_RNG_bytes(outGuid, 16);

  // The server takes a connection's first message as its answer to the login challenge, so
  // nothing may reach a new socket before it ("invalid authorization reply"). A camera keeps
  // going while the connection is lost or being re-established: its video is dropped, not kept
  // for the next connection.
  if (GetStatus() != NJC_STATUS_OK) return;

  RawDataQueueItem *item = new RawDataQueueItem;
  item->type = 0; // begin
  memcpy(item->guid, outGuid, 16);
  item->fourcc = fourcc;
  item->chidx = chidx;
  item->estsize = estsize;
  item->flags = 0;

  m_rawdata_sendq_cs.Enter();
  m_rawdata_sendq.Add(item);
  m_rawdata_sendq_cs.Leave();
}

void NJClient::RawDataSendWrite(const unsigned char guid[16], const void *data, int dataLen, bool isEnd)
{
  if (GetStatus() != NJC_STATUS_OK) return; // see RawDataSendBegin

  RawDataQueueItem *item = new RawDataQueueItem;
  item->type = 1; // data/end
  memcpy(item->guid, guid, 16);
  item->fourcc = 0;
  item->chidx = 0;
  item->estsize = 0;
  item->flags = isEnd ? 1 : 0;
  if (data && dataLen > 0)
  {
    item->data.Resize(dataLen);
    memcpy(item->data.Get(), data, dataLen);
  }

  m_rawdata_sendq_cs.Enter();
  m_rawdata_sendq.Add(item);
  m_rawdata_sendq_cs.Leave();
}

void NJClient::SetVideoChannel(int chidx, unsigned int fourcc)
{
  m_video_chidx = chidx;
  m_video_fourcc = fourcc;
  m_video_active = true;


  // If mid-interval and SPS/PPS is already cached, begin immediately.
  // If SPS/PPS not ready (camera just started), let on_new_interval handle it —
  // sending BEGIN without SPS/PPS causes receiver to fail decoder init (black screen).
  if (!m_video_interval_open && m_interval_pos > 0) {
    m_video_spspps_cs.Enter();
    bool hasSPSPPS = m_video_spspps.GetSize() > 0;
    m_video_spspps_cs.Leave();
    if (hasSPSPPS) {
      RawDataSendBegin(m_video_guid, m_video_fourcc, m_video_chidx, 0);
      m_video_interval_open = true;
      m_video_spspps_cs.Enter();
      RawDataSendWrite(m_video_guid, m_video_spspps.Get(), m_video_spspps.GetSize(), false);
      m_video_spspps_cs.Leave();
    }
  }
}

void NJClient::StopVideoChannel()
{
  // Don't send END immediately — let on_new_interval() handle it at the
  // interval boundary so video END stays synced with audio interval swap.
  // Frames are dropped until then because m_video_active guard check fails.
  m_video_active = false;
}

void NJClient::QueueVideoFrame(const void *data, int len)
{
  if (!m_video_active || !m_video_interval_open || m_video_uplink_hold.load()) return;
  const int uplinkQueue = m_uplinkQueueMsgs.load(std::memory_order_relaxed);
  if (uplinkQueue >= VIDEO_UPLINK_HOLD_MSGS)
  {
    // The uplink fell behind: drop the rest of this interval's frames (the video freezes until
    // the next interval's keyframe) rather than let the queue fill and lose the connection.
    m_video_uplink_hold.store(true);
    SYNCLOG("video uplink busy: hold frames queue=%d", uplinkQueue);
    return;
  }
  if (data && len > 0)
    RawDataSendWrite(m_video_guid, data, len, false);
}

// Per-user video stream helpers
NJClient::VideoRecvState *NJClient::findVideoStream(const char *username, int chidx)
{
  for (int i = 0; i < m_video_streams.GetSize(); i++) {
    VideoRecvState *vs = m_video_streams.Get(i);
    if (vs && vs->stream_chidx == chidx && !strcmp(vs->stream_username, username))
      return vs;
  }
  return NULL;
}

NJClient::VideoRecvState *NJClient::findOrCreateVideoStream(const char *username, int chidx)
{
  VideoRecvState *vs = findVideoStream(username, chidx);
  if (!vs) {
    vs = new VideoRecvState;
    const char *atSign = strchr(username, '@');
    int nameLen = atSign ? (int)(atSign - username) : (int)strlen(username);
    snprintf(vs->key, sizeof(vs->key), "%.*s:%d", nameLen, username, chidx);
    lstrcpyn_safe(vs->stream_username, username, sizeof(vs->stream_username));
    vs->stream_chidx = chidx;
    lstrcpyn_safe(vs->accumulating.username, username, sizeof(vs->accumulating.username));
    vs->accumulating.chidx = chidx;
    m_video_streams.Add(vs);
  }
  return vs;
}

NJClient::VideoRecvState *NJClient::findVideoStreamByGUID(const unsigned char *guid)
{
  for (int i = 0; i < m_video_streams.GetSize(); i++) {
    VideoRecvState *vs = m_video_streams.Get(i);
    if (vs) {
      if (!memcmp(vs->accumulating.guid, guid, 16)) return vs;
      if (vs->append_active && !memcmp(vs->append_guid, guid, 16)) return vs;
      for (int a = 0; a < vs->awaiting_count; a++)
        if (!memcmp(vs->awaiting[a].guid, guid, 16)) return vs;
    }
  }
  return NULL;
}

int NJClient::audioQueuePosition(const char *username, const unsigned char *guid) const
{
  const AudioQueueEntry *e = m_audio_queue.Get();
  for (int i = 0; i < m_audio_queue.GetSize(); i++)
  {
    if (strcmp(e[i].username, username)) continue;
    for (int qi = 0; qi < 3; qi++)
      if (e[i].has[qi] && !memcmp(e[i].guid[qi], guid, 16)) return qi + e[i].hold;
  }
  return -1;
}

void NJClient::releaseRawDownloads(const char *username)
{
  for (int i = m_rawdata_downloads.GetSize() - 1; i >= 0; i--)
  {
    RawDataDownloadTracker *t = m_rawdata_downloads.Get(i);
    if (t && username && strcmp(t->username, username)) continue;
    if (t && t->archive_fp) fclose(t->archive_fp);
    delete t;
    m_rawdata_downloads.Delete(i);
  }
}

int NJClient::audioQueuePositionOfInterval(const char *username, const unsigned char *sessionGuid,
                                           unsigned int interval, bool *passed) const
{
  *passed = false;
  const AudioQueueEntry *e = m_audio_queue.Get();
  for (int i = 0; i < m_audio_queue.GetSize(); i++)
  {
    if (strcmp(e[i].username, username)) continue;
    for (int qi = 0; qi < 3; qi++)
    {
      unsigned int t;
      if (!e[i].has[qi] || !intervalGuidTag(e[i].guid[qi], &t) ||
          memcmp(e[i].guid[qi] + kIntervalTagSession, sessionGuid + kIntervalTagSession, kIntervalTagSessionLen))
        continue;
      if (t == interval) return qi + e[i].hold;
      if ((int)(t - interval) > 0) *passed = true;
    }
  }
  return -1;
}

void NJClient::removeVideoStream(const char *username, int chidx)
{
  for (int i = 0; i < m_video_streams.GetSize(); i++) {
    VideoRecvState *vs = m_video_streams.Get(i);
    if (vs && vs->stream_chidx == chidx && !strcmp(vs->stream_username, username)) {
      delete vs;
      m_video_streams.Delete(i);
      return;
    }
  }
}

void NJClient::SetVideoSPSPPS(const void *data, int len)
{
  m_video_spspps_cs.Enter();
  if (data && len > 0)
  {
    m_video_spspps.Resize(len);
    memcpy(m_video_spspps.Get(), data, len);
  }
  else
  {
    m_video_spspps.Resize(0);
  }
  m_video_spspps_cs.Leave();
}

void NJClient::ResetAllVideoSyncState()
{
  m_video_recv_cs.Enter();
  int resetCount = 0;
  for (int vi = 0; vi < m_video_streams.GetSize(); vi++) {
    VideoRecvState *vs = m_video_streams.Get(vi);
    if (!vs) continue;
    SYNCLOG("FOREGROUND video state reset: key=%s wasSynced=%d lastSeq=%d nextActive=%d accumFrames=%d holdCount=%d",
      vs->key, vs->synced ? 1 : 0, vs->last_played_sender_seq,
      vs->next.active ? 1 : 0, vs->accumulating.frameCount, vs->hold_count);
    vs->accumulating.reset();
    vs->next.reset();
    vs->pending.reset();
    vs->playing.reset();
    for (int a = 0; a < 2; a++) vs->awaiting[a].reset();
    vs->awaiting_count = 0;
    vs->frame_idx = 0;
    vs->expected_frames = 0;
    vs->append_active = false;
    vs->append_to_next = false;
    vs->append_to_pending = false;
    memset(vs->append_guid, 0, 16);
    vs->empty_count = 0;
    vs->hold_count = 0;
    memset(vs->prev_ds_guid, 0, 16);
    vs->synced = false;
    vs->last_played_sender_seq = -1;
    memset(vs->last_played_audio_guid, 0, 16);
    vs->live_delay_q.Empty(true); // drop stale voice-chat frames on foreground reset
    resetCount++;
  }
  m_video_recv_cs.Leave();
  if (resetCount > 0) {
    SYNCLOG("FOREGROUND video sync reset complete: %d streams cleared", resetCount);
  }
}


// A remote user's audio channel switched voice chat on or off. The user-info handler just
// flushed that channel's queued audio, so the video queued or playing for it goes too:
//   - going live, the interval video kept pacing out from `playing` next to the live frames,
//     two streams interleaved into one decoder (frames of two intervals mixed on screen);
//   - going to intervals, the live frames still in the delay line belong to audio that is gone,
//     and the rest of the interval in progress has no sync marker (its first frames went live).
// Going live keeps the download in progress (its guid in `accumulating`) with any half-received
// frame, so the rest of that interval's frames go out live, numbered where they were.
void NJClient::resetVideoForModeChange(const char *username, bool toLive)
{
  m_video_recv_cs.Enter();
  for (int vi = 0; vi < m_video_streams.GetSize(); vi++) {
    VideoRecvState *vs = m_video_streams.Get(vi);
    if (!vs || strcmp(vs->stream_username, username)) continue;

    // Going live: where the download in progress is being written (the buffer it is appended
    // to after a mid-download startPlaying — next, or pending / playing once a swap moved it on —
    // else accumulating), its frame count and any half-received frame.
    VideoRecvBuffer *src = NULL;
    if (toLive && vs->accumulating.active) {
      src = &vs->accumulating;
      if (vs->append_active) {
        VideoRecvBuffer *appended = vs->append_to_pending ? &vs->pending : vs->append_to_next ? &vs->next : &vs->playing;
        if (appended->active && !memcmp(appended->guid, vs->accumulating.guid, 16)) src = appended;
      }
    }
    int liveIdx = 0, partialRemaining = 0;
    WDL_HeapBuf partial;
    if (src) {
      liveIdx = src->frameCount;
      if (src->pending_remaining > 0 && src->frameOffsets.GetSize() > src->frameCount) {
        const int off = src->frameOffsets.Get()[src->frameCount];
        const int len = src->data.GetSize() - off;
        if (len > 0) {
          partial.Resize(len, false);
          memcpy(partial.Get(), (const char *)src->data.Get() + off, len);
          partialRemaining = src->pending_remaining;
        }
      }
    }

    SYNCLOG("MODE-CHANGE video reset: key=%s toLive=%d playing=%d next=%d pending=%d awaiting=%d liveQ=%d keepDownload=%d liveIdx=%d",
      vs->key, toLive ? 1 : 0, vs->playing.active ? 1 : 0, vs->next.active ? 1 : 0, vs->pending.active ? 1 : 0,
      vs->awaiting_count, vs->live_delay_q.GetSize(), src ? 1 : 0, liveIdx);

    vs->next.reset();
    vs->pending.reset();
    vs->playing.reset();
    for (int a = 0; a < 2; a++) vs->awaiting[a].reset();
    vs->awaiting_count = 0;
    vs->frame_idx = 0;
    vs->expected_frames = 0;
    vs->append_active = false;
    vs->append_to_next = false;
    vs->append_to_pending = false;
    memset(vs->append_guid, 0, 16);
    vs->empty_count = 0;
    vs->hold_count = 0;
    memset(vs->prev_ds_guid, 0, 16);
    vs->synced = false;
    vs->last_played_sender_seq = -1;
    memset(vs->last_played_audio_guid, 0, 16);
    vs->live_delay_q.Empty(true);

    if (src) {
      vs->accumulating.data.Resize(0);
      vs->accumulating.frameOffsets.Resize(0);
      vs->accumulating.frameCount = 0;
      vs->accumulating.pending_remaining = 0;
      if (partialRemaining > 0) {
        vs->accumulating.data.Resize(partial.GetSize(), false);
        memcpy(vs->accumulating.data.Get(), partial.Get(), partial.GetSize());
        vs->accumulating.frameOffsets.Resize(1, false);
        vs->accumulating.frameOffsets.Get()[0] = 0;
        vs->accumulating.pending_remaining = partialRemaining;
      }
      vs->live_frame_idx = liveIdx;
    } else {
      vs->accumulating.reset(); // the rest of this download is dropped; the next BEGIN starts clean
    }
  }
  m_video_recv_cs.Leave();
}


DecodeState *NJClient::start_decode(unsigned char *guid, int chanflags, unsigned int fourcc, DecodeMediaBuffer *decbuf)
{
  DecodeState *newstate=new DecodeState;
  if (decbuf)
  {
    decbuf->AddRef();
    newstate->decode_buf=decbuf;
  }
  memcpy(newstate->guid,guid,sizeof(newstate->guid));


  // todo: make plug-in system to allow encoders to add types allowed
  // todo: with a preference for 'fourcc' if specified
  unsigned int types[]={MAKE_NJ_FOURCC('O','G','G','v')}; // only types we understand

  if (!newstate->decode_buf)
  {
    WDL_String s;

    makeFilenameFromGuid(&s,guid);
    int oldl=strlen(s.Get())+1;
    s.Append(".XXXXXXXXX");
    unsigned int x;
    for (x = 0; !newstate->decode_fp && x < sizeof(types)/sizeof(types[0]); x ++)
    {
      type_to_string(types[x],s.Get()+oldl);
      newstate->decode_fp=fopenUTF8(s.Get(),"rb");
    }
  }

  if (newstate->decode_fp||newstate->decode_buf)
  {
    newstate->decode_codec= CreateNJDecoder();
    // run some decoding

    if (newstate->decode_codec)
    {
      while (newstate->decode_codec->Available() <= 0)
      {
        if (newstate->runDecode()) break;
      }
      if (chanflags & 2)
        newstate->is_voice_firstchk=true;
    }
  }

  return newstate;
}

float NJClient::GetOutputPeak(int ch)
{
  if (ch==0) return (float)output_peaklevel[0];
  else if(ch==1) return (float)output_peaklevel[1];
  return (float)(output_peaklevel[0]+output_peaklevel[1])*0.5f;
}

void NJClient::ChatMessage_Send(const char *parm1, const char *parm2, const char *parm3, const char *parm4, const char *parm5)
{
  if (m_netcon && GetStatus() == NJC_STATUS_OK) // nothing before the login (RawDataSendBegin)
  {
    mpb_chat_message m;
    m.parms[0]=parm1;
    m.parms[1]=parm2;
    m.parms[2]=parm3;
    m.parms[3]=parm4;
    m.parms[4]=parm5;
    m_netcon->Send(m.build());
  }
}

void NJClient::process_samples(float **inbuf, int innch, float **outbuf, int outnch, int len, int srate, int offset, int justmonitor, bool isPlaying, bool isSeek, double cursessionpos)
{
                   // -36dB/sec
  double decay=pow(.25*0.25*0.25,len/(double)srate);
  // encode my audio and send to server, if enabled
  int u;
  m_locchan_cs.Enter();
  for (u = 0; u < m_locchannels.GetSize(); u ++)
  {
    Local_Channel *lc=m_locchannels.Get(u);
    if (!justmonitor && lc->channel_idx >= m_max_localch) continue; // server does not allow this channel index
    if (lc->flags & 0x10) continue; // skip video-only channels in monitor mix

    int sc=lc->src_channel&1023;
    int sc_nch=(lc->src_channel&1024)?2:1;

    float *src=NULL,*src2=NULL;
    if (sc >= 0 && sc < innch) src=inbuf[sc]+offset;
    if (sc_nch>1) 
    {
      if (sc+1 >= 0 && sc+1 < innch) src2=inbuf[sc+1]+offset;
      if (!src2) src2=src;
    }

    if (lc->cbf || !src || ChannelMixer)
    {
      // todo: support stereo on chanmixer, silent, and effect processing stuff
      int bytelen=len*(int)sizeof(float);
      if (tmpblock.GetSize() < bytelen) tmpblock.Resize(bytelen);

      if (ChannelMixer && ChannelMixer(ChannelMixer_User,inbuf,offset,innch,sc,(float*)tmpblock.Get(),len))
      {
        // channelmixer succeeded
      }
      else if (src) memcpy(tmpblock.Get(),src,bytelen);
      else memset(tmpblock.Get(),0,bytelen);

      src2=src=(float* )tmpblock.Get();

      // processor
      if (lc->cbf)
      {
        lc->cbf(src,len,lc->cbf_inst);
      }
    }

    // Per-channel send gain on a private copy: the input buffer may feed other local
    // channels at their own level, so it must stay untouched.
    if (src && lc->send_gain != 1.0f)
    {
      const float g = lc->send_gain;
      const int bytelen = len*(int)sizeof(float);
      if (m_sendgain_buf.GetSize() < bytelen*2) m_sendgain_buf.Resize(bytelen*2);
      float *g1 = (float *)m_sendgain_buf.Get(), *g2 = g1 + len;
      int i;
      for (i = 0; i < len; i ++) g1[i] = src[i] * g;
      if (src2 && src2 != src)
      {
        for (i = 0; i < len; i ++) g2[i] = src2[i] * g;
        src2 = g2;
      }
      else if (src2) src2 = g1;
      src = g1;
    }


#ifndef NJCLIENT_NO_XMIT_SUPPORT
    if (!justmonitor)
    {
      if (lc->flags&2)
      {
        if (lc->bcast_active != lc->broadcasting ||
              (lc->bcast_active && lc->m_curwritefile_curbuflen >= LL_CHUNK_SIZE * srate)
           )
        {
          if (lc->bcast_active) lc->m_bq.AddBlock(0,0.0,NULL,0);
          lc->bcast_active = lc->broadcasting;
          lc->m_curwritefile_curbuflen=0.0;
        }
      }
      else if (lc->flags&4)
      {
        if (isSeek|| // if seeked, too long, playing and not broadcasting, or not playing and broadcasting
            lc->m_curwritefile_curbuflen>=SESSION_CHUNK_SIZE*(double)srate || 
            (isPlaying && !lc->bcast_active && lc->broadcasting) ||
            (!isPlaying && lc->bcast_active)
          )
        {
          if (lc->bcast_active)
          {
            lc->m_bq.AddBlock(0,0.0,NULL,0);
          }

          if (lc->broadcasting&&isPlaying)
          {
            lc->bcast_active=true;
            lc->m_bq.AddBlock(0,cursessionpos,NULL,-1); 
          }
          else
            lc->bcast_active=false;

          lc->m_curwritefile_curbuflen=0.0;
        }
      }
      else
        lc->m_curwritefile_curbuflen=0.0;

      if (lc->bcast_active) 
      {
        lc->m_bq.AddBlock(sc_nch,(double)(unsigned int)m_loopcnt,src,len,src2); // startpos: the interval recorded in (see makeIntervalGuid)
        lc->m_curwritefile_curbuflen += len;
      }
    }
#endif

    if (!src2) src2=src;

    // monitor this channel
    bool chan_active = ((!m_issoloactive && !lc->muted) || lc->solo);
    {
      int use_nch=2;
      const int outchanidx = lc->out_chan_index + m_local_chanoffs;
      if (outnch < 2 || (outchanidx&1024)) use_nch=1;
      int idx=(outchanidx & 1023);
      if (idx+use_nch>outnch) idx=outnch-use_nch;
      if (idx< 0)idx=0;

      float *out1=outbuf[idx]+offset;

      float vol1=lc->volume;
      if (use_nch > 1)
      {
        float vol2=vol1;
        float *out2=outbuf[idx+1]+offset;
        if (lc->pan > 0.0f) vol1 *= 1.0f-lc->pan;
        else if (lc->pan < 0.0f) vol2 *= 1.0f+lc->pan;

        float maxf=(float) (lc->decode_peak_vol[0]*decay);
        float maxf2=(float) (lc->decode_peak_vol[1]*decay);

        int x=len;
        while (x--) 
        {
          float f=src[0];

          if (f > maxf) maxf=f;
          else if (f < -maxf) maxf=-f;

          if (chan_active)
            *out1++ += f * vol1;

          f=src2[0];

          if (f > maxf2) maxf2=f;
          else if (f < -maxf2) maxf2=-f;

          if (chan_active)
            *out2++ += f * vol2;

          src++;
          src2++;
        }
        lc->decode_peak_vol[0]=maxf;
        lc->decode_peak_vol[1]=maxf2;
      }
      else
      {
        float maxf=(float) (lc->decode_peak_vol[0]*decay);
        int x=len;
        while (x--) 
        {
          float f=(*src++ + *src2++)*0.5f;
          if (f > maxf) maxf=f;
          else if (f < -maxf) maxf=-f;

          if (chan_active)
            *out1++ += f * vol1;;
        }
        lc->decode_peak_vol[1]=lc->decode_peak_vol[0]=maxf;
      }
    }
  }

  m_locchan_cs.Leave();

  if (!justmonitor)
  {
    // mix in all active (subscribed) channels
    m_users_cs.Enter();
    for (u = 0; u < m_remoteusers.GetSize(); u ++)
    {
      RemoteUser *user=m_remoteusers.Get(u);
      int ch;
      if (!user) continue;

      int a=user->chanpresentmask;
      for (ch = 0; ch < MAX_USER_CHANNELS&&a; ch ++)
      {
        if (a&1)
        {
          float lpan=user->pan+user->channels[ch].pan;
          if (lpan<-1.0)lpan=-1.0;
          else if (lpan>1.0)lpan=1.0;

          bool muteflag;
          if (m_issoloactive) muteflag = !(user->solomask & (1<<ch));
          else muteflag=(user->mutedmask & (1<<ch)) || user->muted;

          mixInChannel(user,ch,muteflag,
            user->volume*user->channels[ch].volume,lpan,
              outbuf,user->channels[ch].out_chan_index + m_remote_chanoffs,len,srate,outnch,offset,decay,isPlaying,isSeek,cursessionpos);
        }
        a>>=1;
      }
    }
    m_users_cs.Leave();


    // write out wave if necessary

    if (waveWrite
#ifndef NJCLIENT_NO_XMIT_SUPPORT
      ||(m_oggWrite&&m_oggComp)
#endif
      )
    {
      m_wavebq->AddBlock(2,0.0,outbuf[0]+offset,len,outbuf[outnch>1]+offset);
    }
  }

  // apply master volume, then
  {
    int x=len;
    float *ptr1=outbuf[0]+offset;
    float maxf1=(float)(output_peaklevel[0]*decay);
    float maxf2=(float)(output_peaklevel[1]*decay);

    if (outnch >= 2)
    {
      float *ptr2=outbuf[1]+offset;
      float vol1=config_mastermute?0.0f:config_mastervolume;
      float vol2=vol1;
      if (config_masterpan > 0.0f) vol1 *= 1.0f-config_masterpan;
      else if (config_masterpan< 0.0f) vol2 *= 1.0f+config_masterpan;

      while (x--)
      {
        float f = *ptr1++ *= vol1;
        if (f > maxf1) maxf1=f;
        else if (f < -maxf1) maxf1=-f;

        f = *ptr2++ *= vol2;
        if (f > maxf2) maxf2=f;
        else if (f < -maxf2) maxf2=-f;
      }
    }
    else
    {
      float vol1=config_mastermute?0.0f:config_mastervolume;
      while (x--)
      {
        float f = *ptr1++ *= vol1;
        if (f > maxf1) maxf1=f;
        else if (f < -maxf1) maxf1=-f;
      }
      maxf2=maxf1;
    }
    output_peaklevel[0]=maxf1;
    output_peaklevel[1]=maxf2;
  }

  // mix in (super shitty) metronome (fucko!!!!)
  if (!justmonitor)
  {
    int metrolen=srate / 100;
    double sc=6000.0/(double)srate;
    int x;
    int um=config_metronome>0.0001f;

    int chidx = m_metro_chidx&0xff;

    double vol1=config_metronome_mute?0.0:config_metronome,vol2=vol1;
    float *ptr1=chidx < outnch ? outbuf[chidx] : NULL,
          *ptr2=chidx < outnch-1 && !(m_metro_chidx&1024) ? outbuf[chidx+1] : NULL;

    if (ptr1 && ptr2)
    {
      if (config_metronome_pan > 0.0f) vol1 *= 1.0f-config_metronome_pan;
      else if (config_metronome_pan< 0.0f) vol2 *= 1.0f+config_metronome_pan;
    }
    if (ptr1) ptr1+=offset;
    if (ptr2) ptr2+=offset;
    for (x = 0; x < len; x ++)
    {
      if (m_metronome_pos <= 0.0)
      {
        m_metronome_state=1;
        m_metronome_tmp=(m_interval_pos+x)<m_metronome_interval;
        m_metronome_pos += (double)m_metronome_interval;
      }
      m_metronome_pos-=1.0;

      if (m_metronome_state>0)
      {
        if (um)
        {
          double val=0.0;
          if (!m_metronome_tmp) val = sin((double)m_metronome_state*sc*2.0) * 0.25;
          else val = sin((double)m_metronome_state*sc);

          if (ptr1) ptr1[x]+=(float)(val*vol1);
          if (ptr2) ptr2[x]+=(float)(val*vol2);
        }
        if (++m_metronome_state >= metrolen) m_metronome_state=0;

      }
    }   
  }

}

static int resampleLengthNeeded(int src_srate, int dest_srate, int dest_len, double *state)
{
  // safety
  if (!src_srate) src_srate=48000;
  if (!dest_srate) dest_srate=48000;
  if (src_srate == dest_srate) return dest_len;
  return (int) (((double)src_srate*(double)dest_len/(double)dest_srate)+*state);

}

static void mixFloatsNIOutput(float *src, int src_srate, int src_nch,  // lengths are sample pairs. input is interleaved samples, output not
                            float **dest, int dest_srate, int dest_nch, 
                            int dest_len, float vol, float pan, double *state, int src_len)
{
  // this resampling code is terrible, sorry, universe
  int x;
  if (pan < -1.0f) pan=-1.0f;
  else if (pan > 1.0f) pan=1.0f;
  if (vol > 4.0f) vol=4.0f;
  if (vol < 0.0f) vol=0.0f;

  if (!src_srate) src_srate=48000;
  if (!dest_srate) dest_srate=48000;

  double vol1=vol,vol2=vol;
  float *dest1=dest[0];
  float *dest2=NULL;
  if (dest_nch > 1)
  {
    dest2=dest[1];
    if (pan < 0.0f)  vol2 *= 1.0f+pan;
    else if (pan > 0.0f) vol1 *= 1.0f-pan;
  }
  

  double rspos=*state;
  double drspos = 1.0;
  if (src_srate != dest_srate) drspos=(double)src_srate/(double)dest_srate;

  for (x = 0; x < dest_len; x ++)
  {
    double ls,rs;
    if (src_srate != dest_srate)
    {
      int ipos = (int)rspos;
      int ipos2 = ipos+1;
      if (ipos >= src_len) ipos=src_len-1;
      if (ipos2 >= src_len) ipos2=src_len-1;
      double fracpos=rspos-ipos; 
      if (src_nch == 2)
      {
        ipos*=2;
        ipos2*=2;
        ls=src[ipos]*(1.0-fracpos) + src[ipos2]*fracpos;
        rs=src[ipos+1]*(1.0-fracpos) + src[ipos2+1]*fracpos;
      }
      else 
      {
        rs=ls=src[ipos]*(1.0-fracpos) + src[ipos2]*fracpos;
      }
      rspos+=drspos;

    }
    else
    {
      if (src_nch == 2)
      {
        int t=x+x;
        ls=src[t];
        rs=src[t+1];
      }
      else
      {
        rs=ls=src[x];
      }
    }

    ls *= vol1;
    if (ls > 1.0) ls=1.0;
    else if (ls<-1.0) ls=-1.0;

    *dest1++ +=(float) ls;

    if (dest_nch > 1)
    {
      rs *= vol2;
      if (rs > 1.0) rs=1.0;
      else if (rs<-1.0) rs=-1.0;

      *dest2++ += (float) rs;
    }
  }
  *state = rspos - (int)rspos;
}



void NJClient::mixInChannel(RemoteUser *user, int chanidx,
                            bool muted, float vol, float pan, float **outbuf, int out_channel, 
                            int len, int srate, int outnch, int offs, double vudecay,
                            bool isPlaying, bool isSeek, double playPos)
{
  RemoteUser_Channel * const userchan = &user->channels[chanidx];
  userchan->decode_peak_vol[0]*=vudecay;
  userchan->decode_peak_vol[1]*=vudecay;

  int llmode=(userchan->flags&2);
  int sessionmode = !llmode && (userchan->flags&4);
  if (userchan->hold_swaps > 0) return; // ds waits for the user's other channels

  overlapFadeState fade_state;
  if (sessionmode)
  {
    if (!isPlaying)
    {
      delete userchan->ds;
      userchan->ds=0;
      return;
    }

    if (isSeek || userchan->curds_lenleft <= 0.0)
    {
      if (userchan->ds)
      {
        userchan->ds->calcOverlap(&fade_state);
        delete userchan->ds;
        userchan->ds=0;
      }
      
      unsigned char guid[16];
      double offs=0.0;

    //  char buf[512];
  //    sprintf(buf,"querying %f\n",playPos);
//      OutputDebugString(buf);
      double mediasr=m_srate;
      if (userchan->GetSessionInfo(playPos,guid,&offs,&userchan->curds_lenleft,1.0/srate) && userchan->curds_lenleft > 16.0/srate)
      {
        userchan->ds=start_decode(guid, userchan->flags, 0, NULL);
        if (userchan->ds&&userchan->ds->decode_codec)
        {
          userchan->ds->applyOverlap(&fade_state);
          mediasr=userchan->ds->decode_codec->GetSampleRate();
          userchan->dump_samples = ((int) (offs * mediasr))*userchan->ds->decode_codec->GetNumChannels();
          if (userchan->dump_samples<0)userchan->dump_samples=0;

/*
          char buf[512];
          char guidstr[256];
          guidtostr(guid,guidstr);
          sprintf(buf,"at %f got %s %.10f %.10f\n",playPos,guidstr,offs*mediasr,userchan->curds_lenleft*mediasr);
          OutputDebugString(buf);
          */
          userchan->curds_lenleft += 100/mediasr;

        }
        else
        {
          delete userchan->ds;
          userchan->ds=0;
        }
      }
      else
      {
      }

      userchan->curds_lenleft *= mediasr;
        
    }

  }

  DecodeState *chan=userchan->ds;
  if (!chan || !chan->decode_codec || (!chan->decode_fp && !chan->decode_buf)) 
  {
    if (llmode && userchan->next_ds[0])
    {
      if (userchan->ds) userchan->ds->calcOverlap(&fade_state);
      delete userchan->ds;
      chan = userchan->ds = userchan->next_ds[0];
      userchan->next_ds[0]=userchan->next_ds[1]; // advance queue
      userchan->next_ds[1]=0;

      if (userchan->ds)
      {
        userchan->ds->applyOverlap(&fade_state);
        writeUserChanLog("v",user,userchan,chanidx);
      }
    }
    if (!chan || !chan->decode_codec || (!chan->decode_fp&&!chan->decode_buf)) 
    {
      userchan->curds_lenleft -= len;
      return;
    }
  }

  const int mdump=0;

  if (userchan->dump_samples>mdump)
  {
    int av=chan->decode_codec->Available();
    if (av > userchan->dump_samples-mdump) av=userchan->dump_samples-mdump;
    chan->decode_codec->Skip(av);
    userchan->dump_samples-=av;
  }

  int needed=0;
  int srcnch=chan->decode_codec->GetNumChannels();
  while (chan->decode_codec->Available() <= (needed=resampleLengthNeeded(chan->decode_codec->GetSampleRate(),srate,len,&chan->resample_state))*srcnch)
  {
    bool done = chan->runDecode(256);
    if (chan->decode_codec->Available() > 0 && chan->is_voice_firstchk)
    {
      chan->is_voice_firstchk=false;
      while (!chan->runDecode(256))
      {
      }
      const int nch = chan->decode_codec->GetNumChannels();
      if (WDL_NORMALLY(nch > 0))
      {
        const int srate = chan->decode_codec->GetSampleRate();
        const int avail = (chan->decode_codec->Available()-userchan->dump_samples)/nch;
        const int skip = avail - (srate*3/4 + needed);
        if (skip > 512)
        {
          userchan->dump_samples += nch * skip;
        }
      }
    }

    if (userchan->dump_samples>mdump)
    {
      int av=chan->decode_codec->Available();
      if (av > userchan->dump_samples-mdump) av=userchan->dump_samples-mdump;
      chan->decode_codec->Skip(av);
      userchan->dump_samples-=av;
    }

    if (done) break;
  }


  int codecavail=chan->decode_codec->Available();
  if (sessionmode) 
  {
    int a= (int)(userchan->curds_lenleft+0.5);
    if (a<1) a=1;

    a*=srcnch;
    if (codecavail >= a) 
    {
      codecavail=a;
    }
  }


  int len_out=len;
  if (llmode ? (codecavail < needed*srcnch) : sessionmode ? (codecavail <= needed*srcnch) : false)
  {
    if (codecavail>0)
    {
      // this is probably not really right, need to do some testing
      needed=codecavail/srcnch;  
      len_out = ((int) ((double)srate / (double)chan->decode_codec->GetSampleRate() * (double) (needed-chan->resample_state)));
      if (len_out<0)len_out=0;
      else if (len_out>len)len_out=len;    
    }
    else
    {
      len_out=0;
    }
  }
  if (sessionmode)
  {
    userchan->curds_lenleft -= needed;
  }

  if (codecavail>0 && codecavail >= needed*srcnch)
  {
    if (userchan->starve_samples > 0) // the download is ahead of playback again
    {
      const char *sn=user->name.Get(), *sat=strchr(sn,'@');
      SYNCLOG("audio STARVE end: user=%.*s ch=%d lost=%.0fms pos=%.2fs swapCnt=%d", sat?(int)(sat-sn):(int)strlen(sn), sn, chanidx,
              userchan->starve_samples*1000.0/srate, m_interval_pos/(double)srate, m_sync_interval_cnt);
      userchan->starve_samples=0;
    }
    float *sptr=chan->decode_codec->Get();

    // process VU meter, yay for powerful CPUs
    if (!muted && vol > 0.0000001) 
    {
      float *p=sptr;
      int l=(needed)*srcnch;
      float maxf=(float) (userchan->decode_peak_vol[0]/vol);
      float maxf2=(float) (userchan->decode_peak_vol[1]/vol);
      if (srcnch>=2) // vu meter + clipping
      {
        l/=2;
        while (l--)
        {
          float f=*p;
          if (f<-1.0f) f=*p=-1.0f;
          else if (f>1.0f) f=*p=1.0f;
          if (f > maxf) maxf=f;
          else if (f < -maxf) maxf=-f;

          f=*++p;
          if (f<-1.0f) f=*p=-1.0f;
          else if (f>1.0f) f=*p=1.0f;
          if (f > maxf2) maxf2=f;
          else if (f < -maxf2) maxf2=-f;
          p++;
        }
      }
      else
      {
        while (l--)
        {
          float f=*p;
          if (f<-1.0f) f=*p=-1.0f;
          else if (f>1.0f) f=*p=1.0f;
          if (f > maxf) maxf=f;
          else if (f < -maxf) maxf=-f;
          p++;
        }
        maxf2=maxf;
      }
      userchan->decode_peak_vol[0]=maxf*vol;
      userchan->decode_peak_vol[1]=maxf2*vol;

      int use_nch=2;
      if (outnch < 2 || (out_channel&1024)) use_nch=1;
      int idx=(out_channel&1023);
      if (idx+use_nch>outnch) idx=outnch-use_nch;
      if (idx< 0)idx=0;

      float lvol=vol;
      float *tmpbuf[2]={outbuf[idx]+offs,use_nch > 1 ? (outbuf[idx+1]+offs) : 0};
      if (use_nch==1 && srcnch>1)
      {
        tmpbuf[1]=tmpbuf[0];
        lvol*=0.5f;
        use_nch=2;
      }

      mixFloatsNIOutput(sptr,
              chan->decode_codec->GetSampleRate(),
              srcnch,
              tmpbuf,
              srate,use_nch,len_out,
              lvol,pan,&chan->resample_state,
              chan->decode_codec->Available() / srcnch);
    }

    // advance the queue
    chan->decode_codec->Skip(needed*srcnch);
  }
  else if (needed>0)
  {
    if (!llmode&&!sessionmode)
    {
      // Playback reached a download still streaming in: silence until its data arrives (what
      // arrives late is skipped). Running out once the download ended is just its end.
      const bool streaming = chan->decode_buf && chan->decode_buf->end_ms <= 0.0;
      if (streaming && userchan->starve_samples <= 0)
      {
        const char *sn=user->name.Get(), *sat=strchr(sn,'@');
        SYNCLOG("audio STARVE begin: user=%.*s ch=%d pos=%.2fs swapCnt=%d", sat?(int)(sat-sn):(int)strlen(sn), sn, chanidx,
                m_interval_pos/(double)srate, m_sync_interval_cnt);
      }
      if (streaming)
      {
        userchan->starve_samples += len;
        userchan->late_ms += len*1000.0/srate;
      }
      userchan->dump_samples+=needed*srcnch - chan->decode_codec->Available();
      chan->decode_codec->Skip(chan->decode_codec->Available());
    }
  }

  if ((llmode||sessionmode) && 
      len_out < len && 
      (userchan->next_ds[0]||(sessionmode&&len_out>0)))
  {
    // call again 
    userchan->curds_lenleft=-10000.0;
    if (userchan->ds) userchan->ds->calcOverlap(&fade_state);
    delete userchan->ds;
    chan = userchan->ds = userchan->next_ds[0];
    userchan->next_ds[0]=userchan->next_ds[1]; // advance queue
    userchan->next_ds[1]=0;
    if (userchan->ds)
    {
      userchan->ds->applyOverlap(&fade_state);
      if (llmode)
        writeUserChanLog("v",user,userchan,chanidx);
    }
    if (sessionmode || (chan && chan->decode_codec && (chan->decode_fp||chan->decode_buf))) 
      mixInChannel(user,chanidx,muted,vol,pan,outbuf,out_channel,len-len_out,srate,outnch,offs+len_out,vudecay,
        isPlaying,false,playPos + len_out/(double)srate);
  }
}

void NJClient::writeUserChanLog(const char *lbl, RemoteUser *user, RemoteUser_Channel *chan, int ch)
{
  char guidstr[64];
  if (!chan || !chan->ds) return;

  guidtostr(chan->ds->guid,guidstr);
  char tmp[1024],tmp2[1024],*p;
  lstrcpyn_safe(p=tmp,user->name.Get(),sizeof(tmp));
  while (*p) { if (*p == '\"') *p = '\''; p++; }

  lstrcpyn_safe(p=tmp2,chan->name.Get(),sizeof(tmp2));
  while (*p) { if (*p == '\"') *p = '\''; p++; }
  writeLog("user %s \"%s\" %d%s \"%s\"\n",guidstr,tmp,ch,lbl,tmp2);
}

// Rejoining the interval grid after voice chat or a re-subscribe.
// Turning voice chat off on a channel flushes its decode queue (flag change), and
// subscribing to it again restarts it from empty, so its first interval lands at
// the shallowest queue position. The user's other interval
// channels keep their depth, which is one interval more after a stall (queued
// intervals are never dropped). Without correction the channels play intervals
// recorded at different times from then on, and the video, anchored to ch0's
// interval GUID, matches only one of them.
// When the channel first has an interval to play, the sibling interval whose
// download began nearest to ours (BEGIN arrival time) gives the queue position ours
// belongs at: that many swaps, ours stays in ds unplayed (holdIntervalChannel).
// Called from on_new_interval after the swap, under m_users_cs.
void NJClient::rejoinIntervalGrid(RemoteUser *user, int ch)
{
  RemoteUser_Channel *chan=&user->channels[ch];
  if (chan->flags & (2|4)) { chan->rejoin_grid=0; return; }
  if (!chan->ds) return; // nothing to place yet
  if (config_align_channels && intervalGuidTag(chan->ds->guid,NULL)) { chan->rejoin_grid=0; return; } // alignUserChannels places it
  const char *uname=user->name.Get(), *at=strchr(uname,'@');
  const int unameLen = at ? (int)(at-uname) : (int)strlen(uname);
  RemoteUser_Channel *ref=NULL;
  bool siblingSilent=false;
  for (int i = 0; i < MAX_USER_CHANNELS && !ref; i ++)
  {
    RemoteUser_Channel *c=&user->channels[i];
    if (i == ch || (c->flags & (0x10|2|4)) || c->rejoin_grid || !(user->chanpresentmask & (1<<i))) continue;
    if (c->ds && !c->hold_swaps) ref=c;
    else siblingSilent=true;
  }
  if (!ref)
  {
    if (!siblingSilent) { chan->rejoin_grid=0; return; } // no interval sibling to follow
    // The sibling plays nothing this swap: retry at the next one. Until then this
    // channel may play off the sibling's grid.
    if (chan->rejoin_grid == 1)
      SYNCLOG("audio REJOIN-WAIT: user=%.*s ch=%d (sibling silent, not aligned yet)", unameLen, uname, ch);
    chan->rejoin_grid=2;
    return;
  }
  // Queue position the sibling has, or will have, for the interval recorded with
  // ours (0 = playing now). Take the sibling interval nearest ours in time: it is k
  // intervals after ours, so ours belongs k positions before it. This holds when
  // the sibling's own interval hasn't arrived yet (k < 0) or was lost from its
  // queue (k > 0).
  // Every channel's interval ENDs at the sender's next boundary, whatever its
  // content; its BEGIN waits for the first upload block, which a silent or quiet
  // channel only fills at that boundary, one interval late. So compare END times
  // when ours has ended, estimating a sibling interval still streaming from one
  // that has ended (queue entries are consecutive intervals); BEGIN times otherwise.
  DecodeState *q[3]={ref->ds,ref->next_ds[0],ref->next_ds[1]};
  const double intervalMs = m_srate > 0 ? 1000.0 * m_interval_length / m_srate : 0.0;
  const double ourEnd = chan->ds->decode_buf ? chan->ds->decode_buf->end_ms : 0.0;
  int ended=-1;
  double endedAt=0.0;
  for (int i = 0; i < 3 && ended < 0; i ++)
    if (q[i] && q[i]->decode_buf && q[i]->decode_buf->end_ms > 0.0) { ended=i; endedAt=q[i]->decode_buf->end_ms; }
  const bool byEnd = ourEnd > 0.0 && ended >= 0;
  int near=-1;
  double nearD=0.0;
  for (int i = 0; i < 3; i ++)
  {
    if (!q[i]) continue;
    double d;
    if (byEnd)
    {
      const double e = q[i]->decode_buf && q[i]->decode_buf->end_ms > 0.0 ?
                       q[i]->decode_buf->end_ms : endedAt + (i - ended) * intervalMs;
      d = e - ourEnd;
    }
    else d = q[i]->begin_ms - chan->ds->begin_ms;
    if (near < 0 || fabs(d) < fabs(nearD)) { near=i; nearD=d; }
  }
  const int k = intervalMs > 0.0 ? (int)floor(nearD / intervalMs + 0.5) : 0;
  int pos = near - k;
  if (pos < 0)
  {
    // the sibling is already past ours: holding can't help, leave it
    SYNCLOG("audio REJOIN-BEHIND: user=%.*s ch=%d siblingPos=%d", unameLen, uname, ch, pos);
    pos = 0;
  }
  chan->rejoin_grid=0;
  const int held = holdIntervalChannel(chan, pos);
  SYNCLOG("audio REJOIN: user=%.*s ch=%d wanted=%d hold=%d nearest=%d (%+.0f ms by %s)",
    unameLen, uname, ch, pos, held, near, nearD, byEnd ? "END" : "BEGIN");
}

void NJClient::makeIntervalGuid(unsigned char *guid, unsigned int interval, int chidx)
{
  if (!m_interval_tag_session_set)
  {
    WDL_RNG_bytes(m_interval_tag_session,sizeof(m_interval_tag_session));
    m_interval_tag_session_set=true;
  }
  // [0..1] stay random
  memcpy(guid+kIntervalTagSession,m_interval_tag_session,kIntervalTagSessionLen);
  guid[8]=(unsigned char)(interval>>24); guid[9]=(unsigned char)(interval>>16);
  guid[10]=(unsigned char)(interval>>8); guid[11]=(unsigned char)interval;
  guid[12]=kIntervalTagMagic0; guid[13]=kIntervalTagMagic1; guid[14]=kIntervalTagVersion;
  guid[15]=(unsigned char)chidx;
}

// Plays a user's interval channels on the same sender interval, the way the video is
// matched to the audio interval named in its marker (docs/VIDEO_SYNC.md §6);
// docs/CHANNEL_ALIGNMENT.md §3. Called after the swap, under m_users_cs. Senders that
// tag their interval GUIDs (makeIntervalGuid) only; others keep the per-channel
// queues (and rejoinIntervalGrid).
// Target: the earliest interval any of the channels plays, so a channel whose
// download became playable late (silence, a quiet or gated input, a slow link) is
// waited for, never dropped. When every channel behind already has the latest
// interval queued, they skip forward to it instead, so corrections don't add an
// interval of delay each time (a channel that keeps waiting overflows its queue).
// Not for a channel that only starts playing at this swap (`joined`: it starts or
// resumes sending, e.g. its Transmit is turned back on): its queue is empty, so it is
// ahead of siblings that are not late — skipping would drop an interval of their
// audio. It waits for them instead.
// A channel ahead of the target waits one swap (silent, its ds kept). Held, live
// (voice chat), session and video channels, channels with nothing to play and
// untagged downloads (the rest of an interval that started in voice chat) are left
// out: they join at a later swap.
void NJClient::alignUserChannels(RemoteUser *user, unsigned int joined)
{
  int chs[MAX_USER_CHANNELS];
  unsigned int iv[MAX_USER_CHANNELS];
  int n=0, untagged=0;
  const unsigned char *session=NULL;
  const char *uname=user->name.Get(), *at=strchr(uname,'@');
  const int unameLen = at ? (int)(at-uname) : (int)strlen(uname);
  for (int ch = 0; ch < MAX_USER_CHANNELS; ch ++)
  {
    RemoteUser_Channel *c=&user->channels[ch];
    if ((c->flags & (0x10|2|4)) || !c->ds || c->hold_swaps > 0) continue;
    if (!((user->submask & user->chanpresentmask) & (1<<ch))) continue;
    unsigned int t;
    if (!intervalGuidTag(c->ds->guid,&t)) { untagged++; continue; }
    if (!session) session=c->ds->guid;
    else if (memcmp(session+kIntervalTagSession,c->ds->guid+kIntervalTagSession,kIntervalTagSessionLen))
      return; // a reconnect mid-swap: wait for one session
    chs[n]=ch; iv[n]=t; n++;
  }
  if (n < 2)
  {
    if (untagged)
      SYNCLOG("audio ALIGN off: user=%.*s untagged=%d (sender without interval tags)", unameLen, uname, untagged);
    return;
  }
  unsigned int lo=iv[0], hi=iv[0];
  bool joinedOnlyAhead=true; // every channel on the latest interval just joined
  for (int i = 1; i < n; i ++)
  {
    if ((int)(iv[i]-lo) < 0) lo=iv[i];
    if ((int)(iv[i]-hi) > 0) hi=iv[i];
  }
  for (int i = 0; i < n; i ++)
    if (iv[i] == hi && !(joined & (1u<<chs[i]))) joinedOnlyAhead=false;
  if (lo == hi)
  {
    SYNCLOG("audio ALIGN ok: user=%.*s channels=%d interval=%u", unameLen, uname, n, lo);
    return;
  }
  bool skip=!joinedOnlyAhead;
  for (int i = 0; i < n && skip; i ++)
  {
    if (iv[i] == hi) continue;
    RemoteUser_Channel *c=&user->channels[chs[i]];
    bool queued=false;
    for (int q = 0; q < 2 && !queued; q ++)
    {
      unsigned int t;
      queued = c->next_ds[q] && intervalGuidTag(c->next_ds[q]->guid,&t) && t == hi;
    }
    if (!queued) skip=false;
  }
  const unsigned int target = skip ? hi : lo;
  for (int i = 0; i < n; i ++)
  {
    RemoteUser_Channel *c=&user->channels[chs[i]];
    const int d=(int)(iv[i]-target);
    if (d < 0)
    {
      // behind, with the target queued: drop the older intervals before it
      int dropped=0;
      unsigned int t=iv[i];
      while (c->ds && intervalGuidTag(c->ds->guid,&t) && (int)(t-target) < 0)
      {
        delete c->ds;
        c->ds=c->next_ds[0];
        c->next_ds[0]=c->next_ds[1];
        c->next_ds[1]=0;
        dropped++;
      }
      SYNCLOG("audio ALIGN: user=%.*s ch=%d interval=%u target=%u skipped=%d",
        unameLen, uname, chs[i], iv[i], target, dropped);
    }
    else if (d > 0)
    {
      // ahead: wait one swap with this interval kept, if one more arrival fits
      // (a full queue would overwrite its last entry: RemoteDownload::startPlaying)
      if (!c->next_ds[1]) c->hold_swaps=1;
      SYNCLOG("audio ALIGN: user=%.*s ch=%d interval=%u target=%u hold=%d",
        unameLen, uname, chs[i], iv[i], target, c->hold_swaps);
    }
  }
}

// Holds ds, unplayed, for up to `swaps` swaps; returns the swaps applied. The queue
// keeps its order. Its capacity (ds + next_ds[0..1]) holds one interval beyond the
// natural depth: one more arrives while ds waits, and a further one would overwrite
// next_ds[1] (RemoteDownload::startPlaying). So a hold is at most one swap, and
// none when an interval is already queued.
// A held ds keeps the crossfade state applied when it was installed at the swap
// (applyOverlap from the previous ds). Rejoining channels had an empty or flushed
// queue, so there was no previous audio to fade from.
int NJClient::holdIntervalChannel(RemoteUser_Channel *chan, int swaps)
{
  const int room = (chan->next_ds[0] || chan->next_ds[1]) ? 0 : 1;
  chan->hold_swaps = swaps < room ? swaps : room;
  return chan->hold_swaps;
}

// A remote interval starts playing at our next swap while its download may still be
// streaming in, only as far ahead of it as the download is old. When a sender's
// intervals begin just before our boundaries (the phase between two clients is random
// per connection and stays until one reconnects), every interval plays a fraction of a
// second ahead of its data and any network hiccup longer than that is a gap — for the
// whole session. Such a download waits one more swap instead: the user plays one
// interval later, with a whole interval of margin.
double NJClient::lateStartGuardMs() const
{
  const double intervalMs = m_srate > 0 ? m_interval_length * 1000.0 / m_srate : 0.0;
  const double guard = config_late_start_guard_ms > 0.0 ? config_late_start_guard_ms : 0.0;
  return intervalMs > 0.0 && intervalMs * 0.25 < guard ? intervalMs * 0.25 : guard;
}

// Age (ms) of the youngest download about to start on one of `user`'s interval channels
// at this swap, when it is younger than lateStartGuardMs(); -1 otherwise. One decision
// for all the user's channels keeps them on the same interval.
double NJClient::lateStartAgeMs(RemoteUser *user) const
{
  const double guard = lateStartGuardMs();
  if (guard <= 0.0) return -1.0;
  const double now = njc_now_ms();
  double youngest = -1.0;
  for (int ch = 0; ch < MAX_USER_CHANNELS; ch ++)
  {
    const RemoteUser_Channel *chan = &user->channels[ch];
    if ((chan->flags & (2|4|0x10)) || chan->hold_swaps > 0) continue;
    if (!((user->submask & user->chanpresentmask) & (1<<ch))) continue;
    const DecodeState *nds = chan->next_ds[0];
    if (!nds || nds->begin_ms <= 0.0) continue;
    const double age = now - nds->begin_ms;
    if (age < guard && (youngest < 0.0 || age < youngest)) youngest = age;
  }
  return youngest;
}

void NJClient::on_new_interval()
{
  m_loopcnt++;
  writeLog("interval %d %.2f %d\n",m_loopcnt,GetActualBPM(),m_active_bpi);

  m_metronome_pos=0.0;

  int u;
  m_locchan_cs.Enter();
  for (u = 0; u < m_locchannels.GetSize(); u ++)
  {
    Local_Channel *lc=m_locchannels.Get(u);
    if (lc->channel_idx >= m_max_localch) continue;
    if (lc->flags & 0x10) continue; // Skip video-only channels

    if (!(lc->flags&(4|2)))  // session mode and voice chat modes use their own (fixed) intervals
    {
      if (lc->bcast_active)
      {
        lc->m_bq.AddBlock(0,0.0,NULL,0);
      }

      int wasact=lc->bcast_active;

      lc->bcast_active = lc->broadcasting;

      if (wasact && !lc->bcast_active)
      {
        lc->m_bq.AddBlock(0,-1.0,NULL,-1);
      }
    }
  }
  m_locchan_cs.Leave();

  m_users_cs.Enter();
  m_audio_queue.Resize(0,false);
  for (u = 0; u < m_remoteusers.GetSize(); u ++)
  {
    RemoteUser *user=m_remoteusers.Get(u);
    int ch;
    const double lateAge = lateStartAgeMs(user);
    if (lateAge >= 0.0)
    {
      const char *un=user->name.Get(), *uat=strchr(un,'@');
      SYNCLOG("audio LATE-START: user=%.*s age=%.0fms guard=%.0fms - plays one interval later",
              uat?(int)(uat-un):(int)strlen(un), un, lateAge, lateStartGuardMs());
    }
//    printf("submask=%d,cpm=%d\n",user->submask , user->chanpresentmask);
    unsigned int joined=0; // channels that start playing at this swap after playing nothing
    for (ch = 0; ch < MAX_USER_CHANNELS; ch ++)
    {
      RemoteUser_Channel *chan=&user->channels[ch];

      if (!(chan->flags&2) && !(chan->flags&4) && chan->hold_swaps > 0)
      {
        chan->hold_swaps--; // ds waits, unplayed, for the user's other channels
      }
      else if (!(chan->flags&(2|4|0x10)) && lateAge >= 0.0)
      {
        // Late start: the finished interval goes, the queue stays — what arrived plays
        // from the next swap, a whole interval ahead of the stream.
        overlapFadeState fade_state;
        if (chan->ds) chan->ds->calcOverlap(&fade_state);
        delete chan->ds;
        chan->ds=0;
      }
      else if (!(chan->flags&2) && !(chan->flags&4))
      {
        chan->dump_samples=0;
        overlapFadeState fade_state;
        const bool played=chan->ds!=0;
        if (chan->ds) chan->ds->calcOverlap(&fade_state);
        delete chan->ds;
        chan->ds=0;
        if ((user->submask & user->chanpresentmask) & (1<<ch)) chan->ds = chan->next_ds[0];
        else delete chan->next_ds[0];
        if (!played && chan->ds) joined|=1u<<ch;
        chan->next_ds[0]=chan->next_ds[1]; // advance queue
        chan->next_ds[1]=0;

        if (chan->ds)
        {
          chan->ds->applyOverlap(&fade_state);
          writeUserChanLog("",user,chan,ch);
        }
      }
    }
    if (config_align_channels) alignUserChannels(user, joined);
    for (ch = 0; ch < MAX_USER_CHANNELS; ch ++)
      if (user->channels[ch].rejoin_grid) rejoinIntervalGrid(user, ch);
#ifdef NINJAMCORE_TEST_HOOKS
    if (m_test_hold_swaps > 0 && m_test_hold_ch >= 0 && m_test_hold_ch < MAX_USER_CHANNELS &&
        user->channels[m_test_hold_ch].ds)
    {
      const char *un=user->name.Get(), *uat=strchr(un,'@');
      const int ul = uat ? (int)(uat-un) : (int)strlen(un);
      if ((int)m_test_hold_user.GetLength() == ul && !strncmp(un, m_test_hold_user.Get(), ul))
      {
        const int held = holdIntervalChannel(&user->channels[m_test_hold_ch], m_test_hold_swaps);
        SYNCLOG("audio TEST-HOLD: user=%.*s ch=%d wanted=%d hold=%d", ul, un, m_test_hold_ch, m_test_hold_swaps, held);
        m_test_hold_swaps = 0;
      }
    }
#endif
    for (ch = 0; ch < MAX_USER_CHANNELS; ch ++)
    {
      RemoteUser_Channel *chan=&user->channels[ch];
      if (!(chan->flags & 0x10) && (chan->ds || chan->next_ds[0] || chan->next_ds[1]))
      {
        int n = m_audio_queue.GetSize();
        AudioQueueEntry *e = m_audio_queue.ResizeOK(n+1,false) ? m_audio_queue.Get()+n : NULL;
        if (e)
        {
          lstrcpyn_safe(e->username, user->name.Get(), sizeof(e->username));
          DecodeState *q[3] = { chan->ds, chan->next_ds[0], chan->next_ds[1] };
          e->hold = chan->hold_swaps;
          for (int qi = 0; qi < 3; qi ++)
          {
            e->has[qi] = q[qi] != NULL;
            if (q[qi]) memcpy(e->guid[qi], q[qi]->guid, 16);
            else memset(e->guid[qi], 0, 16);
          }
        }
      }
    }
  }
  m_users_cs.Leave();

  m_sync_interval_cnt++;

  // DEBUG: log audio state after swap
  for (int du = 0; du < m_remoteusers.GetSize(); du++) {
    RemoteUser *duser = m_remoteusers.Get(du);
    if (duser && duser->name.Get()[0]) {
      const char *dname = duser->name.Get();
      const char *dAt = strchr(dname, '@');
      int dNameLen = dAt ? (int)(dAt - dname) : (int)strlen(dname);
      // Scan all non-video channels — clients can place audio on any index.
      int firstAudioCh = -1;
      bool anyDs = false, anyNds0 = false, anyNds1 = false;
      for (int ci = 0; ci < MAX_USER_CHANNELS; ci++) {
        RemoteUser_Channel *rc = &duser->channels[ci];
        if (rc->flags & 0x10) continue;
        if (rc->ds) { anyDs = true; if (firstAudioCh < 0) firstAudioCh = ci; }
        if (rc->next_ds[0]) anyNds0 = true;
        if (rc->next_ds[1]) anyNds1 = true;
      }
      SYNCLOG("SWAP#%d audio: user=%.*s ch=%d ds=%s nds0=%s nds1=%s",
        m_sync_interval_cnt, dNameLen, dname, firstAudioCh,
        anyDs ? "Y" : "N", anyNds0 ? "Y" : "N", anyNds1 ? "Y" : "N");
      for (int ci = 0; ci < MAX_USER_CHANNELS; ci++) {
        RemoteUser_Channel *rc = &duser->channels[ci];
        if ((rc->flags & 0x10) || !(duser->chanpresentmask & (1<<ci))) continue;
        SYNCLOG("SWAP#%d audio-ch: user=%.*s ch=%d live=%d hold=%d ds=%02x%02x nds0=%s nds1=%s",
          m_sync_interval_cnt, dNameLen, dname, ci, (rc->flags&2)?1:0, rc->hold_swaps,
          rc->ds ? rc->ds->guid[0] : 0, rc->ds ? rc->ds->guid[1] : 0,
          rc->next_ds[0] ? "Y" : "N", rc->next_ds[1] ? "Y" : "N");
      }
    }
  }

  // Video channel: end previous interval and begin new one (same thread as audio)
  const int uplinkQueue = m_uplinkQueueMsgs.load(std::memory_order_relaxed);
  if (m_video_active && uplinkQueue >= VIDEO_UPLINK_SKIP_MSGS) {
    // The uplink is still behind: no video this interval, so audio keeps the connection.
    if (m_video_interval_open)
      RawDataSendWrite(m_video_guid, NULL, 0, true); // END previous
    m_video_interval_open = false;
    SYNCLOG("video uplink busy: skip interval swap=%d queue=%d", m_sync_interval_cnt, uplinkQueue);
  } else if (m_video_active) {
    m_video_uplink_hold.store(false);
    if (m_video_interval_open)
      RawDataSendWrite(m_video_guid, NULL, 0, true); // END previous
    RawDataSendBegin(m_video_guid, m_video_fourcc, m_video_chidx, 0); // BEGIN new
    m_video_interval_open = true;
    // Send sync marker (20 bytes): [4 bytes big-endian m_sync_interval_cnt][16 bytes audio interval GUID].
    // Receiver matches the audio GUID to the audio decode queue to determine exact alignment.
    {
      // Wire format: [4B BE total length=20][4B swap_count][16B audio interval GUID].
      // The 4-byte length prefix is REQUIRED so the receiver's reassembler can identify
      // logical frame boundaries when WRITEs span multiple chunks (large H.264 IDRs).
      // Dispatch path (line ~926) already skips +4 bytes when handing to the application,
      // so the swap+GUID block is what actually gets parsed.
      unsigned char marker[24];
      marker[0] = 0; marker[1] = 0; marker[2] = 0; marker[3] = 20; // BE u32 = 20
      marker[4] = (unsigned char)((m_sync_interval_cnt >> 24) & 0xFF);
      marker[5] = (unsigned char)((m_sync_interval_cnt >> 16) & 0xFF);
      marker[6] = (unsigned char)((m_sync_interval_cnt >> 8) & 0xFF);
      marker[7] = (unsigned char)(m_sync_interval_cnt & 0xFF);
      memset(marker + 8, 0, 16);
      // The GUID of the interval that just ended, from the lowest-index interval-mode audio
      // channel that uploaded it (a non-zero m_curwritefile.guid), not ch0 alone: a channel
      // with Transmit off has no GUID (it is zeroed when the channel stops), and neither has
      // one that starts transmitting at this swap. Voice-chat / session channels (flags 2|4)
      // keep their own intervals, and the video channel (0x10) carries no audio.
      int gch = -1;
      m_locchan_cs.Enter(); // DeleteLocalChannel frees channels under it
      for (int li = 0; li < m_locchannels.GetSize(); li++) {
        Local_Channel *lc = m_locchannels.Get(li);
        if (!lc || (lc->flags & (0x10|4|2)) || (gch >= 0 && lc->channel_idx > gch)) continue;
        bool hasGuid = false;
        for (int gi = 0; gi < 16 && !hasGuid; gi++) hasGuid = lc->m_curwritefile.guid[gi] != 0;
        if (!hasGuid) continue;
        memcpy(marker + 8, lc->m_curwritefile.guid, 16);
        gch = lc->channel_idx;
      }
      m_locchan_cs.Leave();
      SYNCLOG("SEND video marker: swap=%d audioGuid=%02x%02x ch=%d", m_sync_interval_cnt, marker[8], marker[9], gch);
      RawDataSendWrite(m_video_guid, marker, 24, false);
    }
    // Send cached SPS/PPS as second chunk so receiver can init decoder
    m_video_spspps_cs.Enter();
    if (m_video_spspps.GetSize() > 0)
      RawDataSendWrite(m_video_guid, m_video_spspps.Get(), m_video_spspps.GetSize(), false);
    m_video_spspps_cs.Leave();
  } else if (m_video_interval_open) {
    // Video was deactivated mid-interval — send END at interval boundary
    // so it stays synced with the audio interval swap
    RawDataSendWrite(m_video_guid, NULL, 0, true);
    m_video_interval_open = false;
  }

  // Video receive swap — data normally enters next via mid-download startPlaying (WRITE handler).
  // Fallback: if next empty but accumulating has data AND audio is playing, prebuffer.
  m_video_recv_cs.Enter();
  for (int vi = 0; vi < m_video_streams.GetSize(); vi++) {
    VideoRecvState *vs = m_video_streams.Get(vi);
    if (!vs) continue;

    // STAGE 1: Promote previously-matched video (pending → playing).
    // Video that matched at swap N is held in pending and dispatches starting at swap
    // N+1, adding the missing 1-interval delay so video first-frame appears at the
    // moment its corresponding audio becomes audible (audio output buffering ~1 swap).
    if (vs->pending.active && vs->pending.frameCount >= 1) {
      SYNCLOG("SWAP#%d video PROMOTE: key=%s frames=%d vidSeq=%d",
        m_sync_interval_cnt, vs->key, vs->pending.frameCount, vs->pending.sender_seq);
      vs->playing.reset();
      vs->playing.copyFrom(vs->pending);
      vs->pending.reset();
      vs->frame_idx = 0;
    }

    vs->append_active = false;
    vs->append_to_next = false;
    vs->append_to_pending = false;
    memset(vs->append_guid, 0, 16);

    // STAGE 1b: video that was waiting for queued audio (awaiting, oldest first).
    // When its audio becomes ds it takes the DS path (pending, plays from the next
    // swap); if its audio left the queue without playing, drop it.
    while (vs->awaiting_count > 0) {
      VideoRecvBuffer &aw = vs->awaiting[0];
      bool passed = false;
      const int pos = aw.own_interval >= 0 ?
        audioQueuePositionOfInterval(vs->stream_username, aw.audio_guid, (unsigned int)aw.own_interval, &passed) :
        audioQueuePosition(vs->stream_username, aw.audio_guid);
      if (pos > 0) break; // still queued: keep it, and everything behind it
      if (pos < 0 && aw.own_interval >= 0 && !passed) break; // its audio hasn't arrived yet
      // Matched by its own audio: it plays now, and the video behind it (whose marker names
      // that same audio) may still take the pending slot at this swap.
      const bool ownMatch = aw.own_audio || aw.own_interval >= 0;
      if (pos == 0 && ownMatch) {
        // its own audio plays from this swap: play now (like a PREV match)
        SYNCLOG("SWAP#%d video PLAY: key=%s match=ALIGNED vidSeq=%d frames=%d vid=%02x%02x (immediate → playing)",
          m_sync_interval_cnt, vs->key, aw.sender_seq, aw.frameCount, aw.audio_guid[0], aw.audio_guid[1]);
        vs->synced = true;
        vs->last_played_sender_seq = aw.sender_seq;
        memcpy(vs->last_played_audio_guid, aw.audio_guid, 16);
        vs->playing.reset();
        vs->playing.copyFrom(aw);
        vs->frame_idx = 0;
      } else if (pos == 0) {
        SYNCLOG("SWAP#%d video PLAY: key=%s match=QUEUED vidSeq=%d frames=%d vid=%02x%02x (deferred → pending)",
          m_sync_interval_cnt, vs->key, aw.sender_seq, aw.frameCount, aw.audio_guid[0], aw.audio_guid[1]);
        vs->synced = true;
        vs->last_played_sender_seq = aw.sender_seq;
        memcpy(vs->last_played_audio_guid, aw.audio_guid, 16);
        vs->pending.reset();
        vs->pending.copyFrom(aw);
        memcpy(vs->append_guid, vs->pending.guid, 16);
        vs->append_active = true;
        vs->append_to_next = false;
        vs->append_to_pending = true;
      } else {
        SYNCLOG("SWAP#%d video AWAIT-DROP: key=%s vidSeq=%d vid=%02x%02x (its audio left the queue)",
          m_sync_interval_cnt, vs->key, aw.sender_seq, aw.audio_guid[0], aw.audio_guid[1]);
      }
      for (int a = 1; a < vs->awaiting_count; a++) {
        vs->awaiting[a-1].reset();
        vs->awaiting[a-1].copyFrom(vs->awaiting[a]);
      }
      vs->awaiting[--vs->awaiting_count].reset();
      if (pos == 0 && !ownMatch) break; // pending is taken: one audio interval starts per swap
    }

    // Note: stale check on interval_seq was removed. Guid-based WRITE routing
    // already prevents stale data from polluting next. In burst scenarios
    // (e.g., user toggles video off/on), 2 BEGINs can arrive in the same
    // receiver interval — the 2nd BEGIN's data gets labeled with the current
    // interval but plays at SWAP+2 (implicit queue via accumulating→next).
    // A stale check would incorrectly discard that valid queued data.

    if (vs->next.active && vs->next.frameCount >= 1) {
      bool audioHasData = false;
      bool guidMatch = false;
      const unsigned char *videoAudioGuid = vs->next.audio_guid;
      bool hasGuid = false;
      for (int gi = 0; gi < 16; gi++) { if (videoAudioGuid[gi]) { hasGuid = true; break; } }

      DecodeState *senderDs = NULL;
      int matchType = 0; // 0=none, 1=ds, 2=prev
      // The audio this video belongs to (interval m+1 of the marker's interval m) or
      // the marker's own audio waits this swap (alignUserChannels): the video waits too.
      bool audioWaits = false;
      unsigned char waitGuid[16]; // the waiting audio of this video's own interval (m+1)
      memset(waitGuid, 0, 16);
      unsigned int markerInterval = 0;
      const bool markerTagged = hasGuid && intervalGuidTag(videoAudioGuid, &markerInterval);
      for (int ui = 0; ui < m_remoteusers.GetSize(); ui++) {
        RemoteUser *ru = m_remoteusers.Get(ui);
        if (!ru || strcmp(ru->name.Get(), vs->next.username)) continue;
        if (markerTagged)
          for (int ci = 0; ci < MAX_USER_CHANNELS && !audioWaits; ci++) {
            RemoteUser_Channel *rc = &ru->channels[ci];
            unsigned int t;
            if (!(rc->flags & 0x10) && rc->hold_swaps > 0 && rc->ds && intervalGuidTag(rc->ds->guid, &t) &&
                (t == markerInterval || t == markerInterval + 1) &&
                !memcmp(rc->ds->guid + kIntervalTagSession, videoAudioGuid + kIntervalTagSession, kIntervalTagSessionLen))
            {
              audioWaits = true;
              if (t == markerInterval + 1) memcpy(waitGuid, rc->ds->guid, 16);
            }
          }
        // Scan ALL channels (not just channel 0): some implementations
        // (e.g. JamWide) legitimately broadcast audio on non-zero channel
        // indices to keep the video slot free of audio. Prefer a channel
        // whose ds->guid matches the marker's audio_guid; fall back to
        // the first non-video active channel so audioHasData reflects
        // "user is broadcasting", not "user broadcasts on channel 0".
        for (int ci = 0; ci < MAX_USER_CHANNELS; ci++) {
          RemoteUser_Channel *rc = &ru->channels[ci];
          if (rc->flags & 0x10) continue; // skip video channels
          DecodeState *ds = rc->hold_swaps > 0 ? NULL : rc->ds; // held: not playing yet
          if (!ds) continue;
          audioHasData = true;
          if (!senderDs) senderDs = ds; // first-found fallback
          if (hasGuid && !memcmp(ds->guid, videoAudioGuid, 16)) {
            senderDs = ds;
            guidMatch = true;
            matchType = 1;
            break;
          }
        }
        // prev_ds_guid is per-video-state (not per-channel) — check after
        // the channel scan if no current ds matched.
        if (audioHasData && hasGuid && !guidMatch &&
            !memcmp(vs->prev_ds_guid, videoAudioGuid, 16)) {
          guidMatch = true;
          matchType = 2;
        }
        break;
      }

      // VOICE-CHAT DIAG: is this video's user in NINJAM live (flags&2) mode? Log
      // the full sync state so we can see WHY the video mis-syncs against the
      // sooner-playing live (LIVE_PREBUFFER) audio — which ds it matches, the
      // interval offset, whether audio data is present.
      bool videoIsLive = false;
      for (int lui = 0; lui < m_remoteusers.GetSize(); lui++) {
        RemoteUser *lru = m_remoteusers.Get(lui);
        if (!lru || strcmp(lru->name.Get(), vs->next.username)) continue;
        for (int lci = 0; lci < MAX_USER_CHANNELS; lci++)
          if (!(lru->channels[lci].flags & 0x10) && (lru->channels[lci].flags & 2)) { videoIsLive = true; break; }
        break;
      }
      SYNCLOG("SWAP#%d VCDIAG: key=%s live=%d audioHasData=%d guidMatch=%d matchType=%d ds=%02x%02x prev=%02x%02x vid=%02x%02x hasGuid=%d vidSeq=%d",
        m_sync_interval_cnt, vs->key, videoIsLive?1:0, audioHasData?1:0, guidMatch?1:0, matchType,
        senderDs?senderDs->guid[0]:0, senderDs?senderDs->guid[1]:0,
        vs->prev_ds_guid[0], vs->prev_ds_guid[1],
        videoAudioGuid[0], videoAudioGuid[1], hasGuid?1:0, vs->next.sender_seq);

      // HOLD cap: after this many consecutive mismatches, drop next instead of force-playing.
      // Force-playing on mismatch was the primary cause of "video earlier than audio" — by the
      // time we held 3 swaps, the video frame was already 3 intervals ahead of the eventual
      // audio. Dropping a single video interval keeps every subsequent interval aligned.
      const int kHoldCapDrop = 4;
      int videoSenderSeq = vs->next.sender_seq;
      // The audio for this video may be queued behind ds: the receiver's audio runs
      // more than one interval late. Then the video has to wait for it too.
      const int queuedPos = (audioHasData && hasGuid && !guidMatch) ?
                            audioQueuePosition(vs->next.username, videoAudioGuid) : -1;
      if (audioWaits) {
        // Not a mismatch: its audio waits this swap for the user's other channels.
        // Keep the video in awaiting (a BEGIN would discard `next`), keyed to its own
        // audio when known, so it plays when that audio does.
        if (vs->awaiting_count == 2) {
          SYNCLOG("SWAP#%d video AWAIT-DROP: key=%s vidSeq=%d (awaiting full)",
            m_sync_interval_cnt, vs->key, vs->awaiting[0].sender_seq);
          vs->awaiting[0].reset();
          vs->awaiting[0].copyFrom(vs->awaiting[1]);
          vs->awaiting[1].reset();
          vs->awaiting_count = 1;
        }
        VideoRecvBuffer &slot = vs->awaiting[vs->awaiting_count++];
        slot.reset();
        slot.copyFrom(vs->next);
        bool own = false;
        for (int gi = 0; gi < 16 && !own; gi++) own = waitGuid[gi] != 0;
        if (own) { memcpy(slot.audio_guid, waitGuid, 16); slot.own_audio = true; }
        SYNCLOG("SWAP#%d video AWAIT: key=%s (audio aligning) vidSeq=%d vid=%02x%02x own=%d",
          m_sync_interval_cnt, vs->key, videoSenderSeq, slot.audio_guid[0], slot.audio_guid[1], own ? 1 : 0);
        vs->next.reset();
      } else if (!audioHasData) {
        vs->hold_count = 0;
        vs->empty_count = 0;
        SYNCLOG("SWAP#%d video HOLD: key=%s (no audio) vidSeq=%d", m_sync_interval_cnt, vs->key, videoSenderSeq);
      } else if (queuedPos > 0) {
        if (vs->awaiting_count == 2) {
          SYNCLOG("SWAP#%d video AWAIT-DROP: key=%s vidSeq=%d (awaiting full)",
            m_sync_interval_cnt, vs->key, vs->awaiting[0].sender_seq);
          vs->awaiting[0].reset();
          vs->awaiting[0].copyFrom(vs->awaiting[1]);
          vs->awaiting[1].reset();
          vs->awaiting_count = 1;
        }
        VideoRecvBuffer &slot = vs->awaiting[vs->awaiting_count++];
        slot.reset();
        slot.copyFrom(vs->next);
        SYNCLOG("SWAP#%d video AWAIT: key=%s vidSeq=%d frames=%d vid=%02x%02x queuePos=%d",
          m_sync_interval_cnt, vs->key, videoSenderSeq, vs->next.frameCount,
          videoAudioGuid[0], videoAudioGuid[1], queuedPos);
        vs->hold_count = 0;
        vs->empty_count = 0;
        vs->next.reset();
      } else if (hasGuid && !guidMatch) {
        vs->hold_count++;
        vs->empty_count = 0;
        if (vs->hold_count >= kHoldCapDrop) {
          // Resync: drop queued video, mark unsynced. We will re-establish alignment on the
          // next BEGIN/marker. Better one missed interval than persistent drift.
          vs->drop_resync_count++;
          SYNCLOG("SWAP#%d video DROP-RESYNC: key=%s holdCount=%d vidSeq=%d ds=%02x%02x prev=%02x%02x vid=%02x%02x frames=%d totalDrops=%d",
            m_sync_interval_cnt, vs->key, vs->hold_count, videoSenderSeq,
            senderDs->guid[0], senderDs->guid[1],
            vs->prev_ds_guid[0], vs->prev_ds_guid[1],
            videoAudioGuid[0], videoAudioGuid[1], vs->next.frameCount, vs->drop_resync_count);
          vs->next.reset();
          vs->hold_count = 0;
          vs->synced = false;
        } else {
          SYNCLOG("SWAP#%d video HOLD: key=%s holdCount=%d vidSeq=%d ds=%02x%02x prev=%02x%02x vid=%02x%02x",
            m_sync_interval_cnt, vs->key, vs->hold_count, videoSenderSeq,
            senderDs->guid[0], senderDs->guid[1],
            vs->prev_ds_guid[0], vs->prev_ds_guid[1],
            videoAudioGuid[0], videoAudioGuid[1]);
        }
      } else {
        vs->hold_count = 0;
        vs->empty_count = 0;
        // Successful match — record canonical sync point so future SWAPs can detect drift.
        vs->synced = true;
        vs->last_played_sender_seq = videoSenderSeq;
        memcpy(vs->last_played_audio_guid, videoAudioGuid, 16);
        // Adaptive defer based on match type:
        //   DS match: marker.audioGuid == senderDs->guid → that audio is in the decoder
        //             pipeline NOW but only audible during [SWAP+1, SWAP+2] due to the
        //             output buffer. So defer video 1 swap into pending → visible at the
        //             same time as the audio reaches the speaker. ALIGNED.
        //   PREV match: marker.audioGuid == prev_ds_guid → that audio was already
        //               audible during [SWAP-1, SWAP] and is now in the output buffer
        //               finishing playback during [SWAP, SWAP+1]. Play video NOW (no
        //               defer) so video covers the same [SWAP, SWAP+1] window. ALIGNED.
        //   NONE match: rare (legacy 4-byte marker / no audioGuid). Play immediately as
        //               a best-effort fallback.
        bool defer = (matchType == 1); // only DS match needs the 1-swap defer
        SYNCLOG("SWAP#%d video PLAY: key=%s match=%s vidSeq=%d frames=%d ds=%02x%02x prev=%02x%02x vid=%02x%02x (%s)",
          m_sync_interval_cnt, vs->key, matchType == 1 ? "DS" : matchType == 2 ? "PREV" : "NONE",
          videoSenderSeq, vs->next.frameCount,
          senderDs ? senderDs->guid[0] : 0, senderDs ? senderDs->guid[1] : 0,
          vs->prev_ds_guid[0], vs->prev_ds_guid[1],
          videoAudioGuid[0], videoAudioGuid[1],
          defer ? "deferred → pending" : "immediate → playing");
        if (defer) {
          // DS path: hold one swap in pending. Late WRITEs for this interval need to
          // continue accumulating into pending too (otherwise they'd be dropped).
          vs->pending.reset();
          vs->pending.copyFrom(vs->next);
          memcpy(vs->append_guid, vs->pending.guid, 16);
          vs->append_active = true;
          vs->append_to_next = false;
          vs->append_to_pending = true;
        } else {
          // PREV/NONE path: play immediately (audio's already heading out the speaker).
          vs->playing.reset();
          vs->playing.copyFrom(vs->next);
          vs->frame_idx = 0;
        }
        vs->next.reset();
      }
      // While the audio waits, prev keeps the interval that played before it.
      if (!audioWaits) {
        if (senderDs) memcpy(vs->prev_ds_guid, senderDs->guid, 16);
        else memset(vs->prev_ds_guid, 0, 16);
      }
    } else if (vs->accumulating.active && vs->accumulating.frameCount >= 1) {
      // Accumulating-fallback only fires when next is empty but accumulating already has
      // frames before END arrives. This path bypasses the GUID match and so can introduce
      // drift if used too aggressively. Require an established sync (vs->synced) to avoid
      // playing video earlier than its corresponding audio.
      bool audioPlaying = false;
      for (int ui = 0; ui < m_remoteusers.GetSize() && !audioPlaying; ui++) {
        RemoteUser *ru = m_remoteusers.Get(ui);
        if (ru && !strcmp(ru->name.Get(), vs->accumulating.username)) {
          if (ru->channels[0].ds && !ru->channels[0].hold_swaps) audioPlaying = true;
        }
      }
      if (audioPlaying && vs->synced) {
        vs->hold_count = 0;
        vs->empty_count = 0;
        SYNCLOG("SWAP#%d video FALLBACK: key=%s frames=%d", m_sync_interval_cnt, vs->key, vs->accumulating.frameCount);
        vs->playing.reset();
        vs->playing.copyFrom(vs->accumulating);
        memcpy(vs->append_guid, vs->accumulating.guid, 16);
        vs->append_active = true;
        vs->append_to_next = false;
        vs->append_to_pending = false;
        vs->accumulating.data.Resize(0);
        vs->accumulating.frameOffsets.Resize(0);
        vs->accumulating.frameCount = 0;
        vs->frame_idx = 0;
      } else {
        SYNCLOG("SWAP#%d video FALLBACK-HOLD: key=%s audioPlaying=%d synced=%d",
          m_sync_interval_cnt, vs->key, audioPlaying ? 1 : 0, vs->synced ? 1 : 0);
      }
    } else {
      vs->hold_count = 0;
      vs->empty_count++;
      SYNCLOG("SWAP#%d video EMPTY: key=%s emptyCount=%d", m_sync_interval_cnt, vs->key, vs->empty_count);
    }
  }
  m_video_recv_cs.Leave();

  // Notify that audio interval just swapped
  if (IntervalSwap_Callback) {
    IntervalSwap_Callback(IntervalSwap_User);
  }
}  //if (m_enc->isError()) printf("ERROR\n");
  //else printf("YAY\n");


char *NJClient::GetUserState(int idx, float *vol, float *pan, bool *mute)
{
  if (idx<0 || idx>=m_remoteusers.GetSize()) return NULL;
  RemoteUser *p=m_remoteusers.Get(idx);
  if (vol) *vol=p->volume;
  if (pan) *pan=p->pan;
  if (mute) *mute=p->muted;
  return p->name.Get();
}

void NJClient::SetUserState(int idx, bool setvol, float vol, bool setpan, float pan, bool setmute, bool mute)
{
  WDL_MutexLock lock(&m_remotechannel_rd_mutex);
  if (idx<0 || idx>=m_remoteusers.GetSize()) return;
  RemoteUser *p=m_remoteusers.Get(idx);
  if (setvol) p->volume=vol;
  if (setpan) p->pan=pan;
  if (setmute) p->muted=mute;
}

int NJClient::EnumUserChannels(int useridx, int i)
{
  WDL_MutexLock lock(&m_remotechannel_rd_mutex);
  if (useridx<0 || useridx>=m_remoteusers.GetSize()||i<0||i>=MAX_USER_CHANNELS) return -1;
  RemoteUser *user=m_remoteusers.Get(useridx);

  int x;
  for (x = 0; x < 32; x ++)
  {
    if ((user->chanpresentmask & (1<<x)) && !i--) return x;
  }
  return -1;
}

char *NJClient::GetUserChannelState(int useridx, int channelidx, bool *sub, float *vol, float *pan, bool *mute, bool *solo, int *outchannel, int *flags)
{
  WDL_MutexLock lock(&m_remotechannel_rd_mutex);
  if (useridx<0 || useridx>=m_remoteusers.GetSize()||channelidx<0||channelidx>=MAX_USER_CHANNELS) return NULL;
  RemoteUser_Channel *p=m_remoteusers.Get(useridx)->channels + channelidx;
  RemoteUser *user=m_remoteusers.Get(useridx);
  if (!(user->chanpresentmask & (1<<channelidx))) return 0;

  if (sub) *sub=!!(user->submask & (1<<channelidx));
  if (vol) *vol=p->volume;
  if (pan) *pan=p->pan;
  if (mute) *mute=!!(user->mutedmask & (1<<channelidx));
  if (solo) *solo=!!(user->solomask & (1<<channelidx));
  if (outchannel) *outchannel=p->out_chan_index;
  if (flags) *flags=p->flags;
  
  return p->name.Get();
}


void NJClient::SetUserChannelState(int useridx, int channelidx, 
                                   bool setsub, bool sub, bool setvol, float vol, bool setpan, float pan, bool setmute, bool mute, bool setsolo, bool solo, bool setoutch, int outchannel)
{
  WDL_MutexLock lock(&m_remotechannel_rd_mutex);

  if (useridx<0 || useridx>=m_remoteusers.GetSize()||channelidx<0||channelidx>=MAX_USER_CHANNELS) return;
  RemoteUser *user=m_remoteusers.Get(useridx);
  RemoteUser_Channel *p=user->channels + channelidx;
  if (!(user->chanpresentmask & (1<<channelidx))) return;

  if (setsub && !!(user->submask&(1<<channelidx)) != sub) 
  {
    // toggle subscription
    if (!sub)
    {     
      mpb_client_set_usermask su;
      su.build_add_rec(user->name.Get(),(user->submask&=~(1<<channelidx)));
      m_netcon->Send(su.build());

      DecodeState *tmp,*tmp2,*tmp3;
      m_users_cs.Enter();
//      OutputDebugString("flushds (state)\n");
      tmp=p->ds; p->ds=0;
      tmp2=p->next_ds[0]; p->next_ds[0]=0;
      tmp3=p->next_ds[1]; p->next_ds[1]=0;
      p->rejoin_grid=0;
      p->hold_swaps=0;
      m_users_cs.Leave();

      p->dump_samples=0;

      delete tmp;
      delete tmp2;   
      delete tmp3;   
    }
    else
    {
      mpb_client_set_usermask su;
      su.build_add_rec(user->name.Get(),(user->submask|=(1<<channelidx)));
      m_netcon->Send(su.build());
      // Its queue starts empty again while the user's other channels kept theirs:
      // rejoin their interval grid, as after voice chat.
      m_users_cs.Enter();
      p->rejoin_grid=1;
      p->hold_swaps=0;
      m_users_cs.Leave();
    }

  }
  if (setvol) p->volume=vol;
  if (setpan) p->pan=pan;
  if (setoutch) p->out_chan_index=outchannel;
  if (setmute) 
  {
    if (mute)
      user->mutedmask |= (1<<channelidx);
    else
      user->mutedmask &= ~(1<<channelidx);
  }
  if (setsolo)
  {
    if (solo) user->solomask |= (1<<channelidx);
    else user->solomask &= ~(1<<channelidx);

    if (user->solomask) m_issoloactive|=1;
    else
    {
      int x;
      for (x = 0; x < m_remoteusers.GetSize(); x ++)
      {
        if (m_remoteusers.Get(x)->solomask)
          break;
      }
      if (x == m_remoteusers.GetSize()) m_issoloactive&=~1;
    }
  }
}


double NJClient::GetUserSessionPos(int useridx, time_t *lastupdatetime, double *maxlen)
{
  WDL_MutexLock lock(&m_remotechannel_rd_mutex);

  RemoteUser *u=m_remoteusers.Get(useridx);
  if (maxlen) *maxlen=-1.0;
  if (!u) return -1.0;

  if (lastupdatetime)
  {
    *lastupdatetime=u->last_session_pos_updtime;
  }
  if (maxlen)
  {
    int x;
    int a=u->chanpresentmask&u->submask;
    *maxlen=-1.0;
    for (x=0;x<MAX_USER_CHANNELS&&a; x ++)
    {
      if (a&1)
      {
        RemoteUser_Channel *chan=&u->channels[x];
        if (chan->flags&4)
        {
          double v=chan->GetMaxLength();
          if (v > *maxlen) *maxlen=v;
        }
      }
      a>>=1;
    }

  }
  return u->last_session_pos;
}

float NJClient::GetUserChannelPeak(int useridx, int channelidx, int whichch)
{
  WDL_MutexLock lock(&m_remotechannel_rd_mutex);

  if (useridx<0 || useridx>=m_remoteusers.GetSize()||channelidx<0||channelidx>=MAX_USER_CHANNELS) return 0.0f;
  RemoteUser_Channel *p=m_remoteusers.Get(useridx)->channels + channelidx;
  RemoteUser *user=m_remoteusers.Get(useridx);
  if (!(user->chanpresentmask & (1<<channelidx))) return 0.0f;

  if (whichch==0) return (float)p->decode_peak_vol[0];
  if (whichch==1) return (float)p->decode_peak_vol[1];
  return (float) (p->decode_peak_vol[0]+p->decode_peak_vol[1])*0.5f;

}

int NJClient::GetUserChannelDecodedNch(int useridx, int channelidx)
{
  WDL_MutexLock lock(&m_remotechannel_rd_mutex);

  if (useridx<0 || useridx>=m_remoteusers.GetSize()||channelidx<0||channelidx>=MAX_USER_CHANNELS) return 0;
  RemoteUser *user=m_remoteusers.Get(useridx);
  if (!(user->chanpresentmask & (1<<channelidx))) return 0;
  RemoteUser_Channel *p=user->channels + channelidx;
  if (p->ds && p->ds->decode_codec) return p->ds->decode_codec->GetNumChannels();
  return 0;
}

float NJClient::GetLocalChannelPeak(int ch, int whichch)
{
  int x;
  for (x = 0; x < m_locchannels.GetSize() && m_locchannels.Get(x)->channel_idx!=ch; x ++);
  if (x == m_locchannels.GetSize()) return 0.0f;
  Local_Channel *c=m_locchannels.Get(x);
  if (whichch==0) return (float)c->decode_peak_vol[0];
  if (whichch==1) return (float)c->decode_peak_vol[1];
  return (float) (c->decode_peak_vol[0]+c->decode_peak_vol[1])*0.5f;
}

void NJClient::DeleteLocalChannel(int ch)
{
  m_locchan_cs.Enter();
  int x;
  int turd=0;
  for (x = 0; x < m_locchannels.GetSize() && m_locchannels.Get(x)->channel_idx!=ch; x ++);
  if (x < m_locchannels.GetSize())
  {
    bool spoo=m_locchannels.Get(x)->solo;
    delete m_locchannels.Get(x);
    m_locchannels.Delete(x);

    if (spoo)
    {
      for (x = 0; x < m_locchannels.GetSize(); x ++)
      {
        if (m_locchannels.Get(x)->solo) break;
      }
      if (x == m_locchannels.GetSize())
        m_issoloactive&=~2;
    }
    turd++;
  }
  m_locchan_cs.Leave();

  if (turd) NotifyServerOfChannelChange();
}

void NJClient::SetLocalChannelProcessor(int ch, void (*cbf)(float *, int ns, void *), void *inst)
{
  int x;
  for (x = 0; x < m_locchannels.GetSize() && m_locchannels.Get(x)->channel_idx!=ch; x ++);
  if (x < m_locchannels.GetSize()) 
  {
     m_locchan_cs.Enter();
     Local_Channel *c=m_locchannels.Get(x);
     c->cbf=cbf;
     c->cbf_inst=inst;
     m_locchan_cs.Leave();
  }
}

void NJClient::GetLocalChannelProcessor(int ch, void **func, void **inst)
{
  int x;
  for (x = 0; x < m_locchannels.GetSize() && m_locchannels.Get(x)->channel_idx!=ch; x ++);
  if (x == m_locchannels.GetSize()) 
  {
    if (func) *func=0;
    if (inst) *inst=0;
    return;
  }

  Local_Channel *c=m_locchannels.Get(x);
  if (func) *func=(void *)c->cbf;
  if (inst) *inst=c->cbf_inst; 
}

//ch  int  Número de canal local a configurar
//name  const char*  Nombre visible del canal (ej: "guitarra", "voz")
//setsrcch  bool  Si es true, actualiza srcch
//srcch  int  Índice de entrada de audio: 0 para mono, 1024 para estéreo
//setbitrate  bool  Si es true, actualiza el bitrate
//bitrate  int  Bitrate de codificación OGG (ej: 64 o 128 kbps)
//setbcast  bool  Si es true, actualiza si el canal transmite o no
//broadcast  bool  true = transmite audio al servidor; false = no
//setoutch  bool  Si es true, actualiza el canal de salida (monitoring)
//outch  int  Canal de salida local. 0 para L, 1024 para estéreo
//setflags  bool  Si es true, actualiza los flags
//flags  int  Modos especiales (ej: 2 = voz en vivo, 4 = sesión)
void NJClient::SetLocalChannelInfo(int ch, const char *name, bool setsrcch, int srcch,
                                   bool setbitrate, int bitrate, bool setbcast, bool broadcast, bool setoutch, int outch, bool setflags, int flags)
{  
  m_locchan_cs.Enter();
  int x;
  for (x = 0; x < m_locchannels.GetSize() && m_locchannels.Get(x)->channel_idx!=ch; x ++);
  if (x == m_locchannels.GetSize())
  {
    m_locchannels.Add(new Local_Channel);
  }

  Local_Channel *c=m_locchannels.Get(x);
  c->channel_idx=ch;
  if (name) c->name.Set(name);
  if (setsrcch) c->src_channel=srcch;
  if (setbitrate) c->bitrate=bitrate;
  if (setbcast) c->broadcasting=broadcast;
  if (setoutch) c->out_chan_index=outch;
  if (setflags) c->flags=flags;
  m_locchan_cs.Leave();
}

char *NJClient::GetLocalChannelInfo(int ch, int *srcch, int *bitrate, bool *broadcast, int *outch, int *flags)
{
  int x;
  for (x = 0; x < m_locchannels.GetSize() && m_locchannels.Get(x)->channel_idx!=ch; x ++);
  if (x == m_locchannels.GetSize()) return 0;
  Local_Channel *c=m_locchannels.Get(x);
  if (srcch) *srcch=c->src_channel;
  if (bitrate) *bitrate=c->bitrate;
  if (broadcast) *broadcast=c->broadcasting;
  if (outch) *outch=c->out_chan_index;
  if (flags) *flags=c->flags;

  return c->name.Get();
}

int NJClient::EnumLocalChannels(int i)
{
  if (i<0||i>=m_locchannels.GetSize()) return -1;
  return m_locchannels.Get(i)->channel_idx;
}


void NJClient::SetLocalChannelSendGain(int ch, float gain)
{
  if (!(gain >= 0.0f)) gain = 0.0f; // also catches NaN
  m_locchan_cs.Enter();
  int x;
  for (x = 0; x < m_locchannels.GetSize() && m_locchannels.Get(x)->channel_idx!=ch; x ++);
  if (x < m_locchannels.GetSize()) m_locchannels.Get(x)->send_gain = gain;
  m_locchan_cs.Leave();
}

void NJClient::SetLocalChannelMonitoring(int ch, bool setvol, float vol, bool setpan, float pan, bool setmute, bool mute, bool setsolo, bool solo)
{
  m_locchan_cs.Enter();
  int x;
  for (x = 0; x < m_locchannels.GetSize() && m_locchannels.Get(x)->channel_idx!=ch; x ++);
  if (x == m_locchannels.GetSize())
  {
    m_locchannels.Add(new Local_Channel);
  }

  Local_Channel *c=m_locchannels.Get(x);
  c->channel_idx=ch;
  if (setvol) c->volume=vol;
  if (setpan) c->pan=pan;
  if (setmute) c->muted=mute;
  if (setsolo) 
  {
    c->solo = solo;
    if (solo) m_issoloactive|=2;
    else
    {
      int x;
      for (x = 0; x < m_locchannels.GetSize(); x ++)
      {
        if (m_locchannels.Get(x)->solo) break;
      }
      if (x == m_locchannels.GetSize())
        m_issoloactive&=~2;
    }
  }
  m_locchan_cs.Leave();
}

int NJClient::GetLocalChannelMonitoring(int ch, float *vol, float *pan, bool *mute, bool *solo)
{
  int x;
  for (x = 0; x < m_locchannels.GetSize() && m_locchannels.Get(x)->channel_idx!=ch; x ++);
  if (x == m_locchannels.GetSize()) return -1;
  Local_Channel *c=m_locchannels.Get(x);
  if (vol) *vol=c->volume;
  if (pan) *pan=c->pan;
  if (mute) *mute=c->muted;
  if (solo) *solo=c->solo;
  return 0;
}



void NJClient::NotifyServerOfChannelChange()
{
  // Not before our answer to the login challenge (RawDataSendBegin); the login's reply sends it.
  if (m_netcon && (m_in_auth || GetStatus() == NJC_STATUS_OK))
  {
    int x,idx=0;
    mpb_client_set_channel_info sci;
    for (idx = 0; idx < MAX_USER_CHANNELS; idx ++)
    {
      Local_Channel *ch=NULL;
      int mv=0;
      for (x = 0; x < m_locchannels.GetSize(); x ++)
      {
        ch=m_locchannels.Get(x);
        if (ch->channel_idx>mv) mv=ch->channel_idx;

        if (ch->channel_idx==idx) break;
        ch=NULL;
      }

      // if not found 
      if (!ch && idx > mv) break;

      if (ch)
        sci.build_add_rec(ch->name.Get(),0,0,ch->flags);
      else
        sci.build_add_rec("",0,0,0x80);
    }
    m_netcon->Send(sci.build());
  }
}

void NJClient::SetWorkDir(char *path)
{
  m_workdir.Set(path?path:"");

  if (!path || !*path) return;


  if (path[0] && path[strlen(path)-1] != '/' && path[strlen(path)-1] != '\\') 
#ifdef _WIN32
	m_workdir.Append("\\");
#else
	m_workdir.Append("/");
#endif

  // create subdirectories for ogg files
  int a;
//  if (config_savelocalaudio>0) 

  for (a = 0; a < 16; a ++)
  {
    WDL_String tmp(m_workdir.Get());
    char buf[5];
    sprintf(buf,"%x",a);
    tmp.Append(buf);
#ifdef _WIN32
    CreateDirectory(tmp.Get(),NULL);
#else
    mkdir(tmp.Get(),0700);
#endif
  }
}


RemoteUser_Channel::RemoteUser_Channel() : volume(1.0f), pan(0.0f), out_chan_index(0), flags(0), dump_samples(0), ds(NULL), rejoin_grid(0), hold_swaps(0), starve_samples(0), late_ms(0)
{
  decode_peak_vol[0]=decode_peak_vol[1]=0.0;
  memset(next_ds,0,sizeof(next_ds));
  curds_lenleft=0.0;
}

RemoteUser_Channel::~RemoteUser_Channel()
{
  delete ds;
  ds=NULL;
  delete next_ds[0];
  delete next_ds[1];
  memset(next_ds,0,sizeof(next_ds));
  sessioninfo.Empty(true);
}


bool RemoteUser_Channel::GetSessionInfo(double time, unsigned char *guid, double *offs, double *len, double mv)
{
  WDL_MutexLock lock(&sessionlist_mutex);

  mv *= 2.0; // allow one sample poot
  // todo: binary search
  int x;
  for (x = 0; x < sessioninfo.GetSize(); x ++)
  {
    if (time < sessioninfo.Get(x)->start_time-mv) 
    {
      *len = sessioninfo.Get(x)->start_time-time;
      if (*len > 1.0) *len=1.0;
      return false;
    }

    if (time < sessioninfo.Get(x)->start_time+ sessioninfo.Get(x)->length-mv) 
    {
      memcpy(guid,sessioninfo.Get(x)->guid,16);
      if (time < sessioninfo.Get(x)->start_time) 
      {
        *offs=sessioninfo.Get(x)->offset;
        *len = sessioninfo.Get(x)->length + (sessioninfo.Get(x)->start_time-time);
      }
      else
      {
        *offs=(time - sessioninfo.Get(x)->start_time) + sessioninfo.Get(x)->offset;
        *len = (sessioninfo.Get(x)->start_time+sessioninfo.Get(x)->length)-time;
      }
      return true;
    }
  }
  *len = 1.0;
  return false;
}

void RemoteUser_Channel::AddSessionInfo(const unsigned char *guid, double st, double len)
{
  if (st<0.0 || len < 0.2) return;
  const double min_length=0.05;
  const int max_entries=65536;

  // todo: binary search?
  int x;
  for (x = 0; x < sessioninfo.GetSize(); x ++)
  {
    if (st < sessioninfo.Get(x)->start_time) break;
  }
  ChannelSessionInfo *prev=sessioninfo.Get(x-1);
  ChannelSessionInfo *next=sessioninfo.Get(x);



  WDL_MutexLock lock(&sessionlist_mutex);
  // merge this in as a channel

  if (prev)
  {
    if (st < prev->start_time + prev->length)
    {
      if (st+len <= prev->start_time + prev->length-min_length)
      {
        ChannelSessionInfo *ns=new ChannelSessionInfo(guid,st+len,prev->start_time+prev->length - (st+len));
        ns->offset = prev->offset + (ns->start_time-prev->start_time);
        sessioninfo.Insert(x,ns);

        next=NULL; // since our added item is completley contained by this item, we can not check the next item(s)
      }

      prev->length = st-prev->start_time;
      if (prev->length < min_length)
      {
        sessioninfo.Delete(--x);
        delete prev;
        prev=0;
      }
    }
  }
  if (next) 
  {
next_again:
    if (st+len > next->start_time)
    {
      double adj=(st+len) - next->start_time;
      next->start_time += adj;
      next->length -= adj;
      next->offset += adj;

      if (next->length < min_length)
      {
        sessioninfo.Delete(x);
        delete next;
        next=sessioninfo.Get(x);
        if (next) goto next_again;
      }

    }
  }
  if (len >= min_length && sessioninfo.GetSize()<max_entries)
  {
    sessioninfo.Insert(x,new ChannelSessionInfo(guid,st,len));
  }

}



RemoteDownload::RemoteDownload() : chidx(-1), playtime(0), begin_ms(njc_now_ms()), m_fp(0), m_decbuf(0)
{
  memset(&guid,0,sizeof(guid));
  time(&last_time);
}

RemoteDownload::~RemoteDownload()
{
  Close();
}

void RemoteDownload::Close()
{
  if (m_fp) fclose(m_fp);
  m_fp=0;
  if (m_decbuf) m_decbuf->end_ms = njc_now_ms();
  startPlaying(1);
  if (m_decbuf)
  {
    m_decbuf->Release();
    m_decbuf=0;
  }

}

void RemoteDownload::Open(NJClient *parent, unsigned int fourcc, bool forceToDisk)
{    
  m_parent=parent;
  Close();
  m_fp=0;
  m_decbuf=new DecodeMediaBuffer;
  if (!m_decbuf || !parent || parent->config_savelocalaudio>0 || forceToDisk) 
  {
    WDL_String s;
    parent->makeFilenameFromGuid(&s,guid);


    // append extension from fourcc
    char buf[8];
    type_to_string(fourcc, buf);
    s.Append(".");
    s.Append(buf);

    m_fourcc=fourcc;
    m_fp=fopenUTF8(s.Get(),"wb");
  }
}

void RemoteDownload::startPlaying(int force)
{
  if (!m_parent || chidx<0) return;
  if (!force)
  {
    if (playtime)
    {
      if (m_fp && ftell(m_fp)>playtime) force=1;
      else if (m_decbuf && m_decbuf->Size()>playtime) force=1;
    }

  }

  if (force)
    // wait until we have config_play_prebuffer of data to start playing, or if config_play_prebuffer is 0, we are forced to play (download finished)
  {
    int x;
    RemoteUser *theuser;
    for (x = 0; x < m_parent->m_remoteusers.GetSize() && strcmp((theuser=m_parent->m_remoteusers.Get(x))->name.Get(),username.Get()); x ++);
    if (x < m_parent->m_remoteusers.GetSize() && chidx >= 0 && chidx < MAX_USER_CHANNELS)
    {
    //  char buf[512];
  //    sprintf(buf,"download %s:%d flags=%d\n",username.Get(),chidx,theuser->channels[chidx].flags);
//      OutputDebugString(buf);

      if (!(theuser->channels[chidx].flags&4)) // only "play" if not a session channel
      {
        DecodeState *tmp=m_parent->start_decode(guid,theuser->channels[chidx].flags,m_fourcc,m_decbuf);
        if (tmp) tmp->begin_ms = begin_ms;

//        OutputDebugString(tmp?"started new decde\n":"tried to start new decode\n");

        DecodeState *tmp2;
        m_parent->m_users_cs.Enter();
        int useidx=!!theuser->channels[chidx].next_ds[0];
        tmp2=theuser->channels[chidx].next_ds[useidx];
        theuser->channels[chidx].next_ds[useidx]=tmp;
        m_parent->m_users_cs.Leave();
        {
          const char *eName = username.Get();
          const char *eAt = strchr(eName, '@');
          int eNameLen = eAt ? (int)(eAt - eName) : (int)strlen(eName);
          SYNCLOG("audio END: user=%.*s ch=%d slot=%d swapCnt=%d", eNameLen, eName, chidx, useidx, m_parent->m_sync_interval_cnt);
        }
        delete tmp2;
      }
    }
  //  else
//      OutputDebugString("download had no dest!\n");
    chidx=-1;
  }
}

void RemoteDownload::Write(const void *buf, int len)
{
  if (m_fp)
  {
    fwrite(buf,1,len,m_fp);
    fflush(m_fp);
  }
  if (m_decbuf)
  {
    m_decbuf->Write(buf,len);
  }

  startPlaying();  
}


Local_Channel::Local_Channel() : channel_idx(0), src_channel(0), send_gain(1.0f), volume(1.0f), pan(0.0f), 
                muted(false), solo(false), broadcasting(false), 
#ifndef NJCLIENT_NO_XMIT_SUPPORT
                m_enc(NULL), 
                m_enc_bitrate_used(0), 
                m_enc_nch_used(0),
                m_enc_header_needsend(NULL),
#endif
                bcast_active(false), cbf(NULL), cbf_inst(NULL), 
                bitrate(64), m_need_header(true), out_chan_index(0), flags(0), 
                m_curwritefile_starttime(0.0), 
                m_curwritefile_writelen(0.0),
                m_curwritefile_curbuflen(0.0),
                m_wavewritefile(NULL)
{
  decode_peak_vol[0]=decode_peak_vol[1]=0.0;
}


int BufferQueue::GetBlock(WDL_HeapBuf **b, int *attr, double *startpos) // return 0 if got one, 1 if none avail
{
  m_cs.Enter();
  if (m_samplequeue.GetSize()>1)
  {
    *b=m_samplequeue.Get(0);
    WDL_HeapBuf *oa=m_samplequeue.Get(1);
    if (oa && oa->GetSize() == sizeof(AttrStruct))
    {
      AttrStruct *as=(AttrStruct *)oa->Get();
      if (attr)  *attr= as->attr;
      if (startpos) *startpos = as->startpos;
    }
    else 
    {
      if (attr)  *attr=0;
      if (startpos) *startpos = 0.0;
    }

    if (oa) m_emptybufs_attr.Add(oa);
    m_samplequeue.Delete(0);
    m_samplequeue.Delete(0);
    m_cs.Leave();
    return 0;
  }
  m_cs.Leave();
  return 1;
}

void BufferQueue::DisposeBlock(WDL_HeapBuf *b)
{
  m_cs.Enter();
  if (b && b != (WDL_HeapBuf*)-1) m_emptybufs.Add(b);
  m_cs.Leave();
}


void BufferQueue::AddBlock(int attr, double startpos, float *samples, int len, float *samples2)
{
  WDL_HeapBuf *mybuf=0;
  if (len>0)
  {
    m_cs.Enter();

    if (m_samplequeue.GetSize() > 512*2)
    {
      m_cs.Leave();
      return;
    }
    int tmp;
    if ((tmp=m_emptybufs.GetSize()))
    {
      mybuf=m_emptybufs.Get(tmp-1);
      if (mybuf) m_emptybufs.Delete(tmp-1);
    }
    m_cs.Leave();
    if (!mybuf) mybuf=new WDL_HeapBuf;

    int uselen=len*sizeof(float);
    if (samples2)
    {
      uselen+=uselen;
    }

    mybuf->Resize(uselen);

    memcpy(mybuf->Get(),samples,len*sizeof(float));
    if (samples2)
      memcpy((float*)mybuf->Get()+len,samples2,len*sizeof(float));
  }
  else if (len == -1) mybuf=(WDL_HeapBuf *)-1;

  m_cs.Enter();

  WDL_HeapBuf *attrbuf=NULL;
  int esz=m_emptybufs_attr.GetSize();
  if (esz)
  {
    attrbuf=m_emptybufs_attr.Get(esz-1);
    m_emptybufs_attr.Delete(esz-1);
  }

  if (!attrbuf) attrbuf=new WDL_HeapBuf;
  AttrStruct *as=(AttrStruct *)attrbuf->Resize(sizeof(AttrStruct));

  as->attr=attr;
  as->startpos=startpos;

  m_samplequeue.Add(mybuf);
  m_samplequeue.Add(attrbuf);
  
  m_cs.Leave();
}

Local_Channel::~Local_Channel()
{
#ifndef NJCLIENT_NO_XMIT_SUPPORT
  delete m_enc;
  m_enc=0;
  delete m_enc_header_needsend;
  m_enc_header_needsend=0;
#endif

  delete m_wavewritefile;
  m_wavewritefile=0;

}

void NJClient::SetOggOutFile(FILE *fp, int srate, int nch, int bitrate)
{
#ifndef NJCLIENT_NO_XMIT_SUPPORT
  if (m_oggWrite)
  {
    if (m_oggComp)
    {
      m_oggComp->Encode(NULL,0);
      if (m_oggComp->Available())
        fwrite((char *)m_oggComp->Get(),1,m_oggComp->Available(),m_oggWrite);
    }
    fclose(m_oggWrite);
    m_oggWrite=0;
  }
  delete m_oggComp;
  m_oggComp=0;

  if (fp)
  {
    //fucko
    m_oggComp=CreateNJEncoder(srate,nch,bitrate,WDL_RNG_int32());
    m_oggWrite=fp;
  }
#endif
}

