#ifndef _CMOVIEPLAYER
#define _CMOVIEPLAYER

#include "Kyoto/CDvdFile.hpp"
#include "Kyoto/CDvdRequest.hpp"
#include "Kyoto/Math/CVector3f.hpp"

#include "dolphin/thp/THPInfo.h"
#include "rstl/vector.hpp"
#include "types.h"

#include <dolphin/thp/THPFile.h>

#ifdef TARGET_PC
#include <dolphin/gx/GXStruct.h>
#include <vector>
#endif

class CMoviePlayer {
public:
  enum EPlayMode {
    kPM_Stopped,
    kPM_Playing,
  };

  class CTHPTextureSet {
  public:
    CTHPTextureSet(void* y, void* u, void* v, void* audio)
    : x0_y(static_cast< uchar* >(y))
    , x8_u(static_cast< uchar* >(u))
    , x10_v(static_cast< uchar* >(v))
    , x18_audio(static_cast< uchar* >(audio))
    , x20_audioSamples(0)
    , x24_audioSamplesConsumed(0) {}

    void* Y() { return x0_y.get(); }

    void* U() { return x8_u.get(); }

    void* V() { return x10_v.get(); }

    void* Audio() { return x18_audio.get(); }

    uint GetAudioSamples() const { return x20_audioSamples; }

    void SetAudioSamples(uint samples) { x20_audioSamples = samples; }
    uint GetAudioSamplesConsumed() const { return x24_audioSamplesConsumed; }

    void SetAudioSamplesConsumed(uint samples) { x24_audioSamplesConsumed = samples; }

  private:
    rstl::auto_ptr< uchar[] > x0_y;
    rstl::auto_ptr< uchar[] > x8_u;
    rstl::auto_ptr< uchar[] > x10_v;
    rstl::auto_ptr< uchar[] > x18_audio;
    uint x20_audioSamples;
    uint x24_audioSamplesConsumed;
  };

  static void SetSfxVolume(uchar);
  static void SetAudioEnabled(bool enabled);
  static bool GetAudioEnabled();

  CMoviePlayer(const char* path, const float preLoadSeconds, const bool loop,
               const bool deinterlace);
  ~CMoviePlayer();

  void Update(float dt);
  void DecodeFromRead(const void* ptr);

  bool DrawVideo() const;
  void DrawFrame(const CVector3f&, const CVector3f&, const CVector3f&, const CVector3f&);
  void MixAudio(short* out, const short* in, unsigned long samples);

  EPlayMode GetPlayMode() const { return xe0_playMode; }
  void SetPlayMode(EPlayMode mode);
  float GetTotalSeconds() const;
  float GetPlayedSeconds() const;
  uint GetWidth() const;
  uint GetHeight() const;
#ifdef TARGET_PC
  // Half the difference between the drawn picture and a viewport of this size,
  // per axis (negative: bars). The disc's movies are drawn at their pixel size,
  // as on the console; a mod's movie in another size fills the view instead,
  // keeping its shape.
  void PortGetMargins(int vpWidth, int vpHeight, int& xMargin, int& yMargin) const;
  // 0.46.0 test 68: a movie made without `deinterlace` drawn with the GameCube's field lines (every
  // other line, the two fields in turn), one line a row of the screen's pixels where the screen's
  // rows are known (the PS Vita); else whole, as since test 23. The front end's attract movies (the
  // user: "reimplement the interlace effect when the main menu shows videos").
  void PortSetFieldLines(bool on) { xPortFieldLines = on; }
#endif
  bool CanDrawVideo() const { return xac_indexLoad.null(); }
  bool PumpIndexLoad();
  void Rewind();
  bool GetIsFullyCached() const;
  bool GetIsMovieFinishedPlaying() const;
  void DisableLoop() { xf4_24_loop = false; }
  bool IsLooping() const { return xf4_24_loop; }
#ifdef TARGET_PC
  // 0.46.0 test 103: what the playing movies did since the last take (the log's [movie] line).
  struct SPortStats {
    uint shown;                // frames shown, each a new one
    uint decoded;              // decodes begun
    uint late;                 // updates with the next frame due before its decode was done
    uint readLate;             // updates with a decode slot free before the next frame's read was done
    uint slotsFull;            // updates with the read done and every slot taken
    uint reads;                // reads used
    unsigned long long readUs; // their time from post to use, in all
    unsigned long long readMaxUs;
  };
  static void PortTakeStats(SPortStats& out);
#endif

private:
  struct SIndexLoad;
  static void VerifyCallbackStatus();
  static void StaticMyAudioCallback();
  void InitializeTextures();
  void ReadCompleted();
  void PostDVDReadRequestIfNeeded();
#ifdef TARGET_PC
  // 0.42.0 test 21: a texture slot's video decode runs on the side worker (the PS Vita's fourth
  // core): its job, its frame's bytes (copied: the read buffer is freed or reused before the job
  // runs) and where it goes. A slot is shown once its decode has run (PortSlotDecoded).
  struct SPortDecode {
    std::vector< uchar > bytes;
    uint size = 0;
    void* y = nullptr;
    void* u = nullptr;
    void* v = nullptr;
    uint width = 0;
    uint height = 0;
    uint job = 0;
  };
  // 0.46.0 test 102: four texture slots (the game's three), so three frames decode at once. Test
  // 103: five, three still decoding ahead, so a slot is decoded into again only once the frame
  // after it has been shown too (its upload, at its first draw, long done).
  // Test 104: seven, five frames decoding ahead while the movie plays (two while it is stopped, as
  // the game's): in test 103 three ahead left the lanes idle while the frame shown waited for the
  // slowest of them.
  enum { kPortSlots = 7, kPortAhead = 5, kPortAheadStopped = 2 };
  int PortDecodeAhead() const { return xe0_playMode == kPM_Playing ? kPortAhead : kPortAheadStopped; }
  SPortDecode xPortDecodes[kPortSlots];
  // 0.46.0 test 103: each slot's planes' texture objects, made with the slot and kept. A draw
  // loads them as they are, and aurora finds their textures by object without hashing the planes;
  // a decode into the slot names its planes again (a new version), uploaded once at its first draw.
  struct SPortSlotTextures {
    GXTexObj y;
    GXTexObj u;
    GXTexObj v;
    bool made = false;
  };
  SPortSlotTextures xPortTextures[kPortSlots];
  unsigned long long xPortReadPostedUs = 0; // when the read in flight was posted (the [movie] line)
  bool xPortFieldLines = false; // PortSetFieldLines
  bool PortSlotDecoded(int slot);
  void PortWaitDecodes();
  static void PortDecodeJob(void* decode);
  void PortMakeSlotTextures(int slot);
  void PortRenameSlotTextures(int slot);
  void PortDestroySlotTextures();
#endif
  CDvdFile x0_dvdFile;
  THPHeader x28_header;
  THPFrameCompInfo x58_thpComponents;
  THPVideoInfoOld x6c_videoInfo;
  THPAudioInfoOld x74_audioInfo;
  rstl::vector< CTHPTextureSet > x80_textures;
  rstl::auto_ptr< uchar[] > x90_requestBuffer;
  rstl::single_ptr< CDvdRequest > x98_request;
  rstl::vector< rstl::auto_ptr< uchar[] > > x9c_requestQueue;
  rstl::single_ptr< SIndexLoad > xac_indexLoad;
  uint xb0_nextReadSize;
  uint xb4_nextReadOff;
  uint xb8_readSizeWrapped;
  uint xbc_readOffWrapped;
  int xc0_curLoadFrame;
  int xc4_requestFrameWrapped;
  int xc8_curFrame;
  int xcc_decodedTexSlot;
  int xd0_drawTexSlot;
  int xd4_audioSlot;
  int xd8_decodedTexCount;
  float xdc_frameRem;
  EPlayMode xe0_playMode;
  float xe4_totalSeconds;
  float xe8_curSeconds;
  float xec_preLoadSeconds;
  int xf0_preLoadFrames;
  bool xf4_24_loop : 1;
  bool xf4_25_deinterlace : 1;
  bool xf4_26_hasAudio : 1;
  bool xf4_27_fieldFlip : 1;
  uint xf8_cachedBytes;
  int xfc_fieldIndex;
};
CHECK_SIZEOF(CMoviePlayer, 0x100)

#endif // _CMOVIEPLAYER
