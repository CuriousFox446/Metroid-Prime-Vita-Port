#include "Kyoto/Math/CVector3f.hpp"
#include "Kyoto/Basics/CBasics.hpp"

#include <Kyoto/Graphics/CMoviePlayer.hpp>

#include "Kyoto/Audio/CAudioSys.hpp"
#include "Kyoto/Audio/CStaticAudioPlayer.hpp"
#include "Kyoto/Graphics/CGraphics.hpp"
#include "Kyoto/Math/CMath.hpp"
#include "dolphin/PPCArch.h"
#include "dolphin/ai.h"
#include "dolphin/gx/GXVert.h"
#include "dolphin/os.h"
#include <Kyoto/Graphics/CGX.hpp>
#include <Kyoto/Graphics/CTexture.hpp>
#include <rstl/math.hpp>
#include <string.h>

// The movie's texture slots, and the frames decoded ahead of the one shown. 0.46.0 test 102: four on
// the port, so three frames decode at once on the PS Vita's background and movie lanes. The game's
// three (two ahead) were decoded one at a time there: 10 to 16 of the menu movies' 30 frames a
// second at 222 MHz, which played them at a third to a half of their speed. Test 103: five, three
// still ahead. Test 104: seven, five ahead while the movie plays (CMoviePlayer::kPortSlots).
#ifdef TARGET_PC
#define MOVIE_SLOTS kPortSlots
#define MOVIE_AHEAD PortDecodeAhead()
#else
#define MOVIE_SLOTS 3
#define MOVIE_AHEAD 2
#endif

#ifdef TARGET_PC
#include "port_debug.h"
#include "port_disc.h"
#include "port_profile.h"
#include <dolphin/gx/GXExtra.h>
#endif

#include "dolphin/gx/GXGeometry.h"
#include "dolphin/gx/GXTev.h"
#include "dolphin/gx/GXTexture.h"
#include "dolphin/thp/THPAudio.h"
#include "dolphin/thp/THPPlayer.h"
#include "dolphin/thp/THPVideoDecode.h"

#ifdef TARGET_PC
#include <chrono>

namespace {
// 0.46.0 test 103: the [movie] line's counts (CMoviePlayer::PortTakeStats), the game thread's.
CMoviePlayer::SPortStats sPortStats = {};

unsigned long long PortNowUs() {
  return static_cast< unsigned long long >(
      std::chrono::duration_cast< std::chrono::microseconds >(std::chrono::steady_clock::now().time_since_epoch())
          .count());
}
} // namespace
#endif

static int sNumReferences = 0;
static CMoviePlayer* sAudioPlayer;
static const short* curAudioBuffer;
static int soundBufferIndex;
static short soundBuffer[2][320] ATTRIBUTE_ALIGN(32);
static bool sAudioEnabled = true;
static uchar sSfxVolume = 127;

struct CMoviePlayer::SIndexLoad {
  rstl::single_ptr< CDvdRequest > x0_headerRequest;
  rstl::single_ptr< CDvdRequest > x4_videoRequest;
  rstl::single_ptr< CDvdRequest > x8_audioRequest;
  rstl::single_ptr< uchar[] > xc_buffer;
  int x10_state;

  SIndexLoad()
  : xc_buffer(rs_new uchar[64])
  , x10_state(0) {}
};
const unsigned char skInterlacePattern[32] = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static void MyTHPGXRestore() {
  CGX::SetZMode(TRUE, GX_ALWAYS, FALSE);
  CGX::SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_SET);
  CGX::SetNumTexGens(1);
  CGX::SetNumChans(0);
  CGX::SetNumTevStages(1);
  CGX::SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR_NULL);
  CGX::SetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
}

#ifdef TARGET_PC
// 0.46.0 test 68: the field lines' texgen row (t from the quad's position) mapped to the screen's pixel
// rows: t = (row + field) / 4, so the pattern's lines (4 a texture's height, every other one kept)
// fall one to a row of pixels, each row's centre on a texel's centre. The quad is laid out in the
// ortho SetViewportOrtho makes (its z up: the viewport's row 2 * top + height - z), GX's viewport is
// zoomed about its centre for the menus (PortMenuZoom), and the frame is fitted to the screen
// (GXPortGetScreenFit). False where the screen's rows are not known (only the PS Vita's are).
static bool PortFieldLineRow(bool field, float out[4]) {
  const u32 rows = GXPortGetScreenRows();
  const GXRenderModeObj& mode = CGraphics::GetRenderMode();
  float fitLeft = 0.f, fitTop = 0.f, fitWidth = 0.f, fitHeight = 0.f;
  if (rows == 0 || mode.efbHeight == 0 ||
      !GXPortGetScreenFit(mode.fbWidth, mode.efbHeight, &fitLeft, &fitTop, &fitWidth, &fitHeight)) {
    return false;
  }
  const CViewport& vp = CGraphics::GetViewport();
  float centerX = 0.f, centerY = 0.f;
  const float zoom = GXPortGetViewportZoom(&centerX, &centerY);
  const float screen = static_cast< float >(rows);
  const float perUnit = fitHeight * screen / static_cast< float >(mode.efbHeight); // rows a frame line
  // The viewport's row of z: 2 * top + height - z, zoomed about centerY, then on the screen.
  const float zero = static_cast< float >(2 * vp.mTop + vp.mHeight); // the row of z = 0, unzoomed
  const float a = -zoom * perUnit;
  const float b = fitTop * screen + perUnit * (centerY + (zero - centerY) * zoom);
  out[0] = 0.f;
  out[1] = 0.f;
  out[2] = 0.25f * a;
  out[3] = 0.25f * b + (field ? 0.25f : 0.f);
  return true;
}
#endif

static void MyTHPGXYuv2RgbSetup(bool field, bool deinterlace, bool fieldLines) {
#ifdef TARGET_PC
  // Port (0.46.0 test 23): every frame whole. Without `deinterlace` (the attract movies, most of the
  // endings) the GameCube draws one field's lines a frame, an 8x4 pattern's alpha by screen position
  // keeping every other line, and an interlaced TV shows the two fields as one picture. On a
  // progressive screen the other lines stayed black: scanlines, uneven on the Vita's 544 lines and
  // more so zoomed ("the main menu videos are supposed to have this effect ... but it looks kinda
  // off"). The movies' frames are whole pictures (attract0.thp: 640x480, letterboxed like the title).
  // Since test 68 a movie asked for them (PortSetFieldLines: the front end's attract movies) keeps
  // the lines, one to a row of the screen's pixels (PortFieldLineRow), where those rows are known.
  float lineRow[4] = {};
  if (!fieldLines || !PortFieldLineRow(field, lineRow)) {
    deinterlace = true;
  }
#endif
  GXVtxDescList attr[3] = {
      {GX_VA_POS, GX_DIRECT},
      {GX_VA_TEX0, GX_DIRECT},
      {GX_VA_NULL, GX_NONE},
  };
  CGX::SetZMode(TRUE, GX_ALWAYS, FALSE);
  CGX::SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
  CGX::SetNumChans(0);
  CGX::SetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY, FALSE, GX_PTIDENTITY);
  CGX::SetTexCoordGen(GX_TEXCOORD1, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY, FALSE, GX_PTIDENTITY);

  if (deinterlace) {
    CGX::SetNumTexGens(2);
    CGX::SetNumTevStages(4);
  } else {
    CGX::SetNumTexGens(3);
    CGX::SetTexCoordGen(GX_TEXCOORD2, GX_TG_MTX2x4, GX_TG_POS, GX_TEXMTX0, FALSE, GX_PTIDENTITY);

    float n = field ? 0.25f : 0.f;
    float mtx[8] = {0.125f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.25f, n};
#ifdef TARGET_PC
    // The second row the screen's rows (PortFieldLineRow), not the frame's lines.
    mtx[4] = lineRow[0];
    mtx[5] = lineRow[1];
    mtx[6] = lineRow[2];
    mtx[7] = lineRow[3];
#endif
    GXLoadTexMtxImm(reinterpret_cast< MtxPtr >(mtx), GX_TEXMTX0, GX_MTX2x4);
    GXTexObj obj;
    GXInitTexObj(&obj, skInterlacePattern, 8, 4, GX_TF_I8, GX_REPEAT, GX_REPEAT, FALSE);
    GXInitTexObjLOD(&obj, GX_NEAR, GX_NEAR, 0.f, 0.f, 0.f, FALSE, FALSE, GX_ANISO_1);
    GXLoadTexObj(&obj, GX_TEXMAP3);
    CTexture::InvalidateTexmap(GX_TEXMAP3);
    CGX::SetTevOrder(GX_TEVSTAGE4, GX_TEXCOORD2, GX_TEXMAP3, GX_COLOR_NULL);
    CGX::SetStandardTevColorAlphaOp(GX_TEVSTAGE4);
    CGX::SetTevColorIn(GX_TEVSTAGE4, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_CPREV);
    CGX::SetTevAlphaIn(GX_TEVSTAGE4, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA);
    CGX::SetAlphaCompare(GX_LESS, 128, GX_AOP_AND, GX_ALWAYS, 0);
    CGX::SetNumTevStages(5);
  }

  CGX::SetVtxDescv(attr);
  GXSetColorUpdate(TRUE);
  GXSetAlphaUpdate(FALSE);
  GXInvalidateTexAll();
  GXSetVtxAttrFmt(GX_VTXFMT7, GX_VA_POS, GX_CLR_RGBA, GX_F32, 0);
  GXSetVtxAttrFmt(GX_VTXFMT7, GX_VA_TEX0, GX_CLR_RGBA, GX_RGBX8, 0);
  CGX::SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD1, GX_TEXMAP1, GX_COLOR_NULL);
  CGX::SetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_TEXC, GX_CC_KONST, GX_CC_C0);
  CGX::SetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, false, GX_TEVPREV);
  CGX::SetTevAlphaIn(GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_TEXA, GX_CA_KONST, GX_CA_A0);
  CGX::SetTevAlphaOp(GX_TEVSTAGE0, GX_TEV_SUB, GX_TB_ZERO, GX_CS_SCALE_1, false, GX_TEVPREV);
  CGX::SetTevKColorSel(GX_TEVSTAGE0, GX_TEV_KCSEL_K0);
  CGX::SetTevKAlphaSel(GX_TEVSTAGE0, GX_TEV_KASEL_K0_A);
  CGX::SetTevOrder(GX_TEVSTAGE1, GX_TEXCOORD1, GX_TEXMAP2, GX_COLOR_NULL);
  CGX::SetTevColorIn(GX_TEVSTAGE1, GX_CC_ZERO, GX_CC_TEXC, GX_CC_KONST, GX_CC_CPREV);
  CGX::SetTevColorOp(GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_2, false, GX_TEVPREV);
  CGX::SetTevAlphaIn(GX_TEVSTAGE1, GX_CA_ZERO, GX_CA_TEXA, GX_CA_KONST, GX_CA_APREV);
  CGX::SetTevAlphaOp(GX_TEVSTAGE1, GX_TEV_SUB, GX_TB_ZERO, GX_CS_SCALE_1, false, GX_TEVPREV);
  CGX::SetTevKColorSel(GX_TEVSTAGE1, GX_TEV_KCSEL_K1);
  CGX::SetTevKAlphaSel(GX_TEVSTAGE1, GX_TEV_KASEL_K1_A);
  CGX::SetTevOrder(GX_TEVSTAGE2, GX_TEXCOORD0, GX_TEXMAP0, GX_COLOR_NULL);
  CGX::SetTevColorIn(GX_TEVSTAGE2, GX_CC_ZERO, GX_CC_TEXC, GX_CC_ONE, GX_CC_CPREV);
  CGX::SetTevColorOp(GX_TEVSTAGE2, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, true, GX_TEVPREV);
  CGX::SetTevAlphaIn(GX_TEVSTAGE2, GX_CA_TEXA, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV);
  CGX::SetTevAlphaOp(GX_TEVSTAGE2, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, true, GX_TEVPREV);
  CGX::SetTevOrder(GX_TEVSTAGE3, GX_TEXCOORD_NULL, GX_TEXMAP_NULL, GX_COLOR_NULL);
  CGX::SetTevColorIn(GX_TEVSTAGE3, GX_CC_APREV, GX_CC_CPREV, GX_CC_KONST, GX_CC_ZERO);
  CGX::SetTevColorOp(GX_TEVSTAGE3, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, true, GX_TEVPREV);
  CGX::SetTevAlphaIn(GX_TEVSTAGE3, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO);
  CGX::SetTevAlphaOp(GX_TEVSTAGE3, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, true, GX_TEVPREV);
  CGX::SetTevKColorSel(GX_TEVSTAGE3, GX_TEV_KCSEL_K2);
  const GXColorS10 color = {-90, 0, -114, 135};
  GXSetTevColorS10(GX_TEVREG0, color);
  const GXColor kColor0 = {0, 0, 226, 88};
  CGX::SetTevKColor(GX_KCOLOR0, kColor0);
  const GXColor kColor1 = {179, 0, 0, 182};
  CGX::SetTevKColor(GX_KCOLOR1, kColor1);
  const GXColor kColor2 = {255, 0, 255, 128};
  CGX::SetTevKColor(GX_KCOLOR2, kColor2);
}

static void MyTHPYuv2RgbTextureSetup(void* y, void* u, void* v, ushort width, ushort height) {
  GXTexObj yTex;
  GXInitTexObj(&yTex, y, width, height, GX_TF_I8, GX_CLAMP, GX_CLAMP, FALSE);
  GXInitTexObjLOD(&yTex, GX_NEAR, GX_NEAR, 0.f, 0.f, 0.f, FALSE, FALSE, GX_ANISO_1);
  GXLoadTexObj(&yTex, GX_TEXMAP0);

  GXTexObj uTex;
  GXInitTexObj(&uTex, u, width / 2, height / 2, GX_TF_I8, GX_CLAMP, GX_CLAMP, FALSE);
  GXInitTexObjLOD(&uTex, GX_NEAR, GX_NEAR, 0.f, 0.f, 0.f, FALSE, FALSE, GX_ANISO_1);
  GXLoadTexObj(&uTex, GX_TEXMAP1);

  GXTexObj vTex;
  GXInitTexObj(&vTex, v, static_cast< s16 >(width / 2), height / 2, GX_TF_I8, GX_CLAMP, GX_CLAMP,
               FALSE);
  GXInitTexObjLOD(&vTex, GX_NEAR, GX_NEAR, 0.f, 0.f, 0.f, FALSE, FALSE, GX_ANISO_1);
  GXLoadTexObj(&vTex, GX_TEXMAP2);

  // Each draw makes new objects for a new frame: destroyed now, the draw still samples them, but
  // aurora doesn't keep every frame's textures on the GPU until its idle sweep (600 frames).
  GXDestroyTexObj(&yTex);
  GXDestroyTexObj(&uTex);
  GXDestroyTexObj(&vTex);

  CTexture::InvalidateTexmap(GX_TEXMAP0);
  CTexture::InvalidateTexmap(GX_TEXMAP1);
  CTexture::InvalidateTexmap(GX_TEXMAP2);
}

CMoviePlayer::CMoviePlayer(const char* path, const float preLoadSeconds, const bool loop,
                           const bool deinterlace)
: x0_dvdFile(path)
, xac_indexLoad(rs_new SIndexLoad)
, xb0_nextReadSize(0)
, xb4_nextReadOff(0)
, xb8_readSizeWrapped(0)
, xbc_readOffWrapped(0)
, xc0_curLoadFrame(0)
, xc4_requestFrameWrapped(0)
, xc8_curFrame(0)
, xcc_decodedTexSlot(0)
, xd0_drawTexSlot(-1)
, xd4_audioSlot(-1)
, xd8_decodedTexCount(0)
, xdc_frameRem(0.f)
, xe0_playMode(kPM_Playing)
, xe4_totalSeconds(0.f)
, xe8_curSeconds(0.f)
, xec_preLoadSeconds(preLoadSeconds)
, xf0_preLoadFrames(0)
, xf4_24_loop(loop)
, xf4_25_deinterlace(deinterlace)
, xf4_26_hasAudio(false)
, xf4_27_fieldFlip(false)
, xf8_cachedBytes(0)
, xfc_fieldIndex(0) {

  static bool sThpInitialized = false;
  if (!sThpInitialized) {
    sThpInitialized = true;
    THPInit();
  }
  ++sNumReferences;
  VerifyCallbackStatus();
  xac_indexLoad->x0_headerRequest = x0_dvdFile.SyncRead(xac_indexLoad->xc_buffer.get(), 64);
}

bool CMoviePlayer::PumpIndexLoad() {
  if (xac_indexLoad.null()) {
    return false;
  }
  uchar* const buffer = xac_indexLoad->xc_buffer.get();
  bool hasVideo;
  bool hasAudio;
  switch (xac_indexLoad->x10_state) {
  case 0:
    if (xac_indexLoad->x0_headerRequest->IsComplete()) {
      memcpy(&x28_header, buffer, sizeof(THPHeader));
      x28_header.mVersion = CBasics::SwapBytes(static_cast< uint >(x28_header.mVersion));
      x28_header.mBufferSize = CBasics::SwapBytes(static_cast< uint >(x28_header.mBufferSize));
      x28_header.mAudioMaxSamples =
          CBasics::SwapBytes(static_cast< uint >(x28_header.mAudioMaxSamples));
      x28_header.mFrameRate = CBasics::SwapBytes(x28_header.mFrameRate);
      x28_header.mNumFrames = CBasics::SwapBytes(static_cast< uint >(x28_header.mNumFrames));
      x28_header.mFirstFrameSize =
          CBasics::SwapBytes(static_cast< uint >(x28_header.mFirstFrameSize));
      x28_header.mMovieDataSize =
          CBasics::SwapBytes(static_cast< uint >(x28_header.mMovieDataSize));
      x28_header.mCompInfoDataOffsets =
          CBasics::SwapBytes(static_cast< uint >(x28_header.mCompInfoDataOffsets));
      x28_header.mOffsetDataOffsets =
          CBasics::SwapBytes(static_cast< uint >(x28_header.mOffsetDataOffsets));
      x28_header.mMovieDataOffsets =
          CBasics::SwapBytes(static_cast< uint >(x28_header.mMovieDataOffsets));
      x28_header.mFinalFrameDataOffsets =
          CBasics::SwapBytes(static_cast< uint >(x28_header.mFinalFrameDataOffsets));
      xac_indexLoad->x0_headerRequest =
          x0_dvdFile.AsyncSeekRead(buffer, 32, kSO_Begin, x28_header.mCompInfoDataOffsets);
      ++xac_indexLoad->x10_state;
    } else {
      return true;
    }
  case 1: {
    if (xac_indexLoad->x0_headerRequest->IsComplete()) {
      memcpy(&x58_thpComponents, buffer, sizeof(THPFrameCompInfo));
      x58_thpComponents.mNumComponents =
          CBasics::SwapBytes(static_cast< uint >(x58_thpComponents.mNumComponents));
      xac_indexLoad->x0_headerRequest = nullptr;
      uchar* audioBuffer = buffer + 32;
      int offset = x28_header.mCompInfoDataOffsets + sizeof(THPFrameCompInfo);
      for (uint i = 0; i < x58_thpComponents.mNumComponents; ++i) {
        switch (x58_thpComponents.mFrameComp[i]) {
        case 0:
          xac_indexLoad->x4_videoRequest = x0_dvdFile.AsyncSeekRead(buffer, 32, kSO_Begin, offset);
          offset += sizeof(THPVideoInfoOld);
          break;
        case 1:
          xac_indexLoad->x8_audioRequest =
              x0_dvdFile.AsyncSeekRead(audioBuffer, 32, kSO_Begin, offset);
          offset += sizeof(THPAudioInfoOld);
          xf4_26_hasAudio = true;
          break;
        }
      }
      ++xac_indexLoad->x10_state;
    } else {
      return true;
    }
  }
  case 2: {
    bool complete = true;
    hasVideo = xac_indexLoad->x4_videoRequest.get() != nullptr;
    hasAudio = xac_indexLoad->x8_audioRequest.get() != nullptr;
    if (hasVideo && !xac_indexLoad->x4_videoRequest->IsComplete()) {
      complete = false;
    }
    if (hasAudio && !xac_indexLoad->x8_audioRequest->IsComplete()) {
      complete = false;
    }
    if (!complete) {
      return true;
    }
    if (hasVideo) {
      memcpy(&x6c_videoInfo, buffer, sizeof(THPVideoInfoOld));
      x6c_videoInfo.mXSize = CBasics::SwapBytes(static_cast< uint >(x6c_videoInfo.mXSize));
      x6c_videoInfo.mYSize = CBasics::SwapBytes(static_cast< uint >(x6c_videoInfo.mYSize));
    }
    if (hasAudio) {
      memcpy(&x74_audioInfo, buffer + 32, sizeof(THPAudioInfoOld));
      x74_audioInfo.mSndChannels =
          CBasics::SwapBytes(static_cast< uint >(x74_audioInfo.mSndChannels));
      x74_audioInfo.mSndFrequency =
          CBasics::SwapBytes(static_cast< uint >(x74_audioInfo.mSndFrequency));
      x74_audioInfo.mSndNumSamples =
          CBasics::SwapBytes(static_cast< uint >(x74_audioInfo.mSndNumSamples));
    }
  }
  }

  xac_indexLoad = nullptr;
  x80_textures.reserve(MOVIE_SLOTS);
  xb4_nextReadOff = x28_header.mMovieDataOffsets;
  xb0_nextReadSize = x28_header.mFirstFrameSize;
  xb8_readSizeWrapped = x28_header.mFirstFrameSize;
  xbc_readOffWrapped = x28_header.mMovieDataOffsets;
  xe4_totalSeconds = x28_header.mNumFrames / x28_header.mFrameRate;
  if (xec_preLoadSeconds < 0.f) {
    xec_preLoadSeconds = xe4_totalSeconds;
    xf0_preLoadFrames = x28_header.mNumFrames;
  } else if (xec_preLoadSeconds > 0.f) {
    xf0_preLoadFrames =
        rstl::min_val(static_cast< uint >(x28_header.mNumFrames),
                      static_cast< uint >(xec_preLoadSeconds * x28_header.mFrameRate));
    xec_preLoadSeconds = rstl::min_val(xec_preLoadSeconds, xe4_totalSeconds);
  }
  if (xf0_preLoadFrames > 0) {
    x9c_requestQueue.reserve(xf0_preLoadFrames);
  }
  PostDVDReadRequestIfNeeded();
  return false;
}

CMoviePlayer::~CMoviePlayer() {
#ifdef TARGET_PC
  PortWaitDecodes(); // they write into the slots' planes, freed with this
  PortDestroySlotTextures();
#endif
  --sNumReferences;
  VerifyCallbackStatus();
  if (sAudioPlayer == this) {
    sAudioPlayer = nullptr;
  }
}

void CMoviePlayer::InitializeTextures() {
#ifdef TARGET_PC
  // The decoder writes whole 8x4 texture tiles, which a size the disc never
  // uses (900 lines: 450 of chroma) does not divide into.
  const uint chromaWidth = (x6c_videoInfo.mXSize + 1) / 2;
  const uint chromaHeight = (x6c_videoInfo.mYSize + 1) / 2;
  const uint ySize = ((x6c_videoInfo.mXSize + 7) & ~7) * ((x6c_videoInfo.mYSize + 3) & ~3);
  const uint uvSize = ((chromaWidth + 7) & ~7) * ((chromaHeight + 3) & ~3);
#else
  const uint ySize = OSRoundUp32B(x6c_videoInfo.mXSize * x6c_videoInfo.mYSize);
  const uint uvSize = OSRoundUp32B(x6c_videoInfo.mXSize * x6c_videoInfo.mYSize / 4);
#endif
  const uint audioSize = x28_header.mAudioMaxSamples * 4;
  for (int i = 0; i < x80_textures.capacity(); ++i) {
    void* y = rs_new uchar[ySize];
    void* u = rs_new uchar[uvSize];
    void* v = rs_new uchar[uvSize];
    void* audio = rs_new uchar[audioSize];
    DCFlushRangeNoSync(y, ySize);
    DCFlushRangeNoSync(u, uvSize);
    DCFlushRangeNoSync(v, uvSize);
    DCFlushRangeNoSync(audio, audioSize);
    x80_textures.push_back(CTHPTextureSet(y, u, v, audio));
#ifdef TARGET_PC
    PortMakeSlotTextures(i);
#endif
  }

  PPCSync();
  xcc_decodedTexSlot = 0;
  xd0_drawTexSlot = -1;
  xd4_audioSlot = -1;
}

void CMoviePlayer::PostDVDReadRequestIfNeeded() {
  if (xc0_curLoadFrame < x28_header.mNumFrames) {
    // Port: 32 spare bytes, since the THP decoder's bit reader reads a few bytes past the scan data.
    x90_requestBuffer =
        rstl::auto_ptr< uchar[] >(rs_new uchar[((xb0_nextReadSize + 31) & ~31) + 32]);
    x98_request = x0_dvdFile.AsyncSeekRead(x90_requestBuffer.get(), xb0_nextReadSize, kSO_Begin,
                                           xb4_nextReadOff);
#ifdef TARGET_PC
    xPortReadPostedUs = PortNowUs();
#endif
  }
}

void CMoviePlayer::ReadCompleted() {
#ifdef TARGET_PC
  if (xe0_playMode == kPM_Playing && xPortReadPostedUs != 0) {
    const unsigned long long took = PortNowUs() - xPortReadPostedUs;
    ++sPortStats.reads;
    sPortStats.readUs += took;
    if (took > sPortStats.readMaxUs) {
      sPortStats.readMaxUs = took;
    }
  }
  xPortReadPostedUs = 0;
#endif
  x98_request = nullptr;
  if (xc0_curLoadFrame == x9c_requestQueue.size() && xf0_preLoadFrames > xc0_curLoadFrame) {
    x9c_requestQueue.push_back(x90_requestBuffer);
    xf8_cachedBytes += xb0_nextReadSize;
  }
  xb4_nextReadOff += xb0_nextReadSize;
  xb0_nextReadSize = CBasics::SwapBytes(*reinterpret_cast< const uint* >(x90_requestBuffer.get()));
  ++xc0_curLoadFrame;
  if (xc0_curLoadFrame == xf0_preLoadFrames) {
    if (xc0_curLoadFrame == x28_header.mNumFrames) {
      xb8_readSizeWrapped = x28_header.mFirstFrameSize;
      xbc_readOffWrapped = x28_header.mMovieDataOffsets;
    } else {
      xb8_readSizeWrapped = xb0_nextReadSize;
      xbc_readOffWrapped = xb4_nextReadOff;
    }
  }
  if (xc0_curLoadFrame >= x28_header.mNumFrames && xf4_24_loop) {
    xb4_nextReadOff = xbc_readOffWrapped;
    xb0_nextReadSize = xb8_readSizeWrapped;
    xc0_curLoadFrame = xf0_preLoadFrames;
  }
}

void CMoviePlayer::DecodeFromRead(const void* ptr) {
  uchar work[4096 + 32];
  void* alignedWork = reinterpret_cast< void* >((reinterpret_cast< uintptr_t >(work) + 31) & ~31);
  if (x80_textures.empty()) {
    InitializeTextures();
  }
  CTHPTextureSet& texture = x80_textures[xcc_decodedTexSlot];
  const uint* sizes = static_cast< const uint* >(ptr) + 2;
  const uchar* dataStart =
      static_cast< const uchar* >(ptr) + 8 + x58_thpComponents.mNumComponents * 4;
  uint offset = 0;
  texture.SetAudioSamplesConsumed(0);
  texture.SetAudioSamples(0);
  for (uint i = 0; i < x58_thpComponents.mNumComponents; ++i) {
    const uchar* data = dataStart + offset;
    if (x58_thpComponents.mFrameComp[i] == 0) {
#ifdef TARGET_PC
      // Bounded by the component's size and the planes' picture: the decoder
      // reads ahead of its last bit, and a corrupt frame could claim any size.
      PORT_ZONE_TIMED("movie: THP video decode");
      const uint videoBytes = CBasics::SwapBytes(sizes[0]);
      // 0.42.0 test 21: on the side worker where there is one (25 to 50 ms a frame of the game
      // thread's in test 20's title and file select screens). The slot's last decode runs out first;
      // the bytes are copied with 32 spare for the bit reader, as the read buffer has them. Test 23:
      // in its background lane, below MusyX's mixer, which a 15 to 40 ms decode must not hold up.
      // 0.46.0 test 102: on the first background or movie lane with nothing queued, three at once.
      SPortDecode& decode = xPortDecodes[xcc_decodedTexSlot];
      if (decode.job != 0) {
        GXPortBackgroundJobWait(decode.job);
        decode.job = 0;
      }
      // 0.46.0 test 103: the slot's planes named again before they change (a new version).
      PortRenameSlotTextures(xcc_decodedTexSlot);
      if (xe0_playMode == kPM_Playing) {
        ++sPortStats.decoded;
      }
      decode.bytes.assign(data, data + videoBytes);
      decode.bytes.resize(videoBytes + 32, 0);
      decode.size = videoBytes;
      decode.y = texture.Y();
      decode.u = texture.U();
      decode.v = texture.V();
      decode.width = x6c_videoInfo.mXSize;
      decode.height = x6c_videoInfo.mYSize;
      decode.job = GXPortBackgroundJobSubmit(&CMoviePlayer::PortDecodeJob, &decode);
      if (decode.job == 0) {
        THPVideoDecodeBounded(data, videoBytes, texture.Y(), texture.U(), texture.V(),
                              x6c_videoInfo.mXSize, x6c_videoInfo.mYSize);
      }
#else
      THPVideoDecode(const_cast< uchar* >(data), texture.Y(), texture.U(), texture.V(),
                     alignedWork);
#endif
    } else if (x58_thpComponents.mFrameComp[i] == 1) {
      const uint samples =
          THPAudioDecode(static_cast< short* >(texture.Audio()), const_cast< uchar* >(data), 0);
      const BOOL interrupts = OSDisableInterrupts();
      texture.SetAudioSamples(samples);
      texture.SetAudioSamplesConsumed(0);
      OSRestoreInterrupts(interrupts);
    }
    offset += CBasics::SwapBytes(*sizes++);
  }
  if (++xcc_decodedTexSlot == x80_textures.size()) {
    xcc_decodedTexSlot = 0;
  }
}

void CMoviePlayer::Update(float dt) {
  if (xc0_curLoadFrame < xf0_preLoadFrames) {
    if (!x98_request.null() && x98_request->IsComplete()) {
      ReadCompleted();
      if (xc0_curLoadFrame >= x9c_requestQueue.size() && xc0_curLoadFrame < xf0_preLoadFrames &&
          x9c_requestQueue.size() < x28_header.mNumFrames) {
        PostDVDReadRequestIfNeeded();
      }
    }
  } else if (!x98_request.null()) {
    bool canDecode = false;
    if (xc4_requestFrameWrapped >= x9c_requestQueue.size() &&
        xc0_curLoadFrame >= x9c_requestQueue.size()) {
      canDecode = true;
    }
#ifdef TARGET_PC
    if (canDecode && xe0_playMode == kPM_Playing) {
      // 0.46.0 test 103: what held the next decode back (the [movie] line).
      const bool readDone = x98_request->IsComplete();
      if (!readDone && xd8_decodedTexCount < MOVIE_AHEAD) {
        ++sPortStats.readLate;
      } else if (readDone && xd8_decodedTexCount >= MOVIE_AHEAD) {
        ++sPortStats.slotsFull;
      }
    }
#endif
    if (x98_request->IsComplete() && xd8_decodedTexCount < MOVIE_AHEAD && canDecode) {
      DecodeFromRead(x90_requestBuffer.get());
      ReadCompleted();
      PostDVDReadRequestIfNeeded();
      ++xd8_decodedTexCount;
      ++xc4_requestFrameWrapped;
      if (xc4_requestFrameWrapped >= x28_header.mNumFrames && xf4_24_loop) {
        xc4_requestFrameWrapped = 0;
      }
    }
  }
  if (x98_request.null() && xe0_playMode == kPM_Playing &&
      x9c_requestQueue.size() < x28_header.mNumFrames) {
    PostDVDReadRequestIfNeeded();
  }
  if (xd8_decodedTexCount < MOVIE_AHEAD && xe0_playMode == kPM_Playing &&
      xc4_requestFrameWrapped < xf0_preLoadFrames) {
    const int frame = rstl::min_val(xc4_requestFrameWrapped, x9c_requestQueue.size() - 1);
    if (frame == -1) {
      return;
    }
    DecodeFromRead(x9c_requestQueue[frame].get());
    ++xd8_decodedTexCount;
    ++xc4_requestFrameWrapped;
    if (xc4_requestFrameWrapped >= x28_header.mNumFrames && xf4_24_loop) {
      xc4_requestFrameWrapped = 0;
    }
  }
  if (xd8_decodedTexCount > 0 && xe0_playMode == kPM_Playing) {
    xe8_curSeconds += dt;
    if (xf4_24_loop) {
      xe8_curSeconds = CMath::ModF(xe8_curSeconds, xe4_totalSeconds);
    } else {
      xe8_curSeconds = rstl::min_val(xe8_curSeconds, xe4_totalSeconds);
    }
    float remainder = xdc_frameRem - dt;
    const float frameDt = 1.f / x28_header.mFrameRate;
    if (remainder <= 0.f) {
#ifdef TARGET_PC
      // The next slot's decode is the side worker's: until it has run, the frame shown stays (as
      // when a decode here fell behind), and its time is owed (the remainder stays spent).
      const int portNext = xd0_drawTexSlot + 1 >= static_cast< int >(x80_textures.size()) ? 0 : xd0_drawTexSlot + 1;
      if (!xf4_27_fieldFlip && !PortSlotDecoded(portNext)) {
        ++sPortStats.late;
        xdc_frameRem = remainder;
        return;
      }
#endif
      if (!xf4_27_fieldFlip) {
        if (++xd0_drawTexSlot >= x80_textures.size()) {
          xd0_drawTexSlot = 0;
        }
#ifdef TARGET_PC
        ++sPortStats.shown;
#endif
        const BOOL interrupts = OSDisableInterrupts();
        if (xd4_audioSlot == -1) {
          xd4_audioSlot = 0;
        }
        OSRestoreInterrupts(interrupts);
        --xd8_decodedTexCount;
        ++xc8_curFrame;
        if (xc8_curFrame == x28_header.mNumFrames && xf4_24_loop) {
          xc8_curFrame = 0;
        }
        remainder += frameDt;
        xfc_fieldIndex = 0;
      } else {
        remainder += dt;
        xf4_27_fieldFlip = false;
      }
    }
    xdc_frameRem = remainder;
  }
}

void CMoviePlayer::DrawFrame(const CVector3f& v1, const CVector3f& v2, const CVector3f& v3,
                             const CVector3f& v4) {
  if (xd0_drawTexSlot == -1) {
    return;
  }
  CGraphics::SetUseVideoFilter(xf4_25_deinterlace);
  const BOOL interrupts = OSDisableInterrupts();
  sAudioPlayer = this;
  OSRestoreInterrupts(interrupts);
  CTHPTextureSet& texture = x80_textures[xd0_drawTexSlot];
  const bool field = CGraphics::GetDolphinLastFrameAbove();
  const bool deinterlace = xf4_25_deinterlace;
#ifdef TARGET_PC
  MyTHPGXYuv2RgbSetup(field, deinterlace, xPortFieldLines);
#else
  MyTHPGXYuv2RgbSetup(field, deinterlace, false);
#endif
#ifdef TARGET_PC
  // 0.46.0 test 103: the slot's own texture objects (PortMakeSlotTextures), where each draw made
  // new ones and aurora hashed the three planes again every frame to find their textures (some 6 ms
  // of the FIFO processor's menu frame at 222 MHz).
  if (xPortTextures[xd0_drawTexSlot].made) {
    SPortSlotTextures& slotTextures = xPortTextures[xd0_drawTexSlot];
    GXLoadTexObj(&slotTextures.y, GX_TEXMAP0);
    GXLoadTexObj(&slotTextures.u, GX_TEXMAP1);
    GXLoadTexObj(&slotTextures.v, GX_TEXMAP2);
    CTexture::InvalidateTexmap(GX_TEXMAP0);
    CTexture::InvalidateTexmap(GX_TEXMAP1);
    CTexture::InvalidateTexmap(GX_TEXMAP2);
  } else {
    MyTHPYuv2RgbTextureSetup(texture.Y(), texture.U(), texture.V(), x6c_videoInfo.mXSize,
                             x6c_videoInfo.mYSize);
  }
#else
  MyTHPYuv2RgbTextureSetup(texture.Y(), texture.U(), texture.V(), x6c_videoInfo.mXSize,
                           x6c_videoInfo.mYSize);
#endif
  CGX::Begin(GX_TRIANGLEFAN, GX_VTXFMT7, 4);
  GXPosition3f32(v1.GetX(), v1.GetY(), v1.GetZ());
  GXTexCoord2u16(0, 0);
  GXPosition3f32(v3.GetX(), v3.GetY(), v3.GetZ());
  GXTexCoord2u16(0, 1);
  GXPosition3f32(v4.GetX(), v4.GetY(), v4.GetZ());
  GXTexCoord2u16(1, 1);
  GXPosition3f32(v2.GetX(), v2.GetY(), v2.GetZ());
  GXTexCoord2u16(1, 0);
  CGX::End();
  MyTHPGXRestore();
  if (xfc_fieldIndex == 0 && field) {
    xf4_27_fieldFlip = true;
  }
  ++xfc_fieldIndex;
}

void CMoviePlayer::SetPlayMode(const EPlayMode mode) { xe0_playMode = mode; }

float CMoviePlayer::GetTotalSeconds() const { return xe4_totalSeconds; }

float CMoviePlayer::GetPlayedSeconds() const { return xe8_curSeconds + xdc_frameRem; }

bool CMoviePlayer::GetIsFullyCached() const { return x9c_requestQueue.size() >= xf0_preLoadFrames; }

bool CMoviePlayer::GetIsMovieFinishedPlaying() const {
  return !xf4_24_loop && xc8_curFrame == x28_header.mNumFrames;
}

void CMoviePlayer::Rewind() {
  if (!x98_request.null()) {
    x98_request->PostCancelRequest();
    x98_request = nullptr;
  }

  x90_requestBuffer = rstl::auto_ptr< uchar[] >(nullptr);
  xb0_nextReadSize = x28_header.mFirstFrameSize;
  xb4_nextReadOff = x28_header.mMovieDataOffsets;
  xb8_readSizeWrapped = x28_header.mFirstFrameSize;
  xbc_readOffWrapped = x28_header.mMovieDataOffsets;
  xc0_curLoadFrame = 0;
  xc4_requestFrameWrapped = 0;
  xc8_curFrame = 0;
  xcc_decodedTexSlot = 0;
  xd0_drawTexSlot = -1;
  xd4_audioSlot = -1;
  xd8_decodedTexCount = 0;
  xdc_frameRem = 0.f;
  xe8_curSeconds = 0.f;
#ifdef TARGET_PC
  PortWaitDecodes(); // before the planes they write are freed
  PortDestroySlotTextures();
#endif
  x80_textures.clear();
}

#ifdef TARGET_PC
bool CMoviePlayer::PortSlotDecoded(int slot) {
  SPortDecode& decode = xPortDecodes[slot];
  if (decode.job != 0 && GXPortBackgroundJobDone(decode.job)) {
    decode.job = 0;
  }
  return decode.job == 0;
}

void CMoviePlayer::PortWaitDecodes() {
  for (SPortDecode& decode : xPortDecodes) {
    if (decode.job != 0) {
      GXPortBackgroundJobWait(decode.job);
      decode.job = 0;
    }
  }
}

void CMoviePlayer::PortMakeSlotTextures(int slot) {
  SPortSlotTextures& t = xPortTextures[slot];
  if (t.made) {
    GXDestroyTexObj(&t.y);
    GXDestroyTexObj(&t.u);
    GXDestroyTexObj(&t.v);
  }
  CTHPTextureSet& texture = x80_textures[slot];
  const ushort width = x6c_videoInfo.mXSize;
  const ushort height = x6c_videoInfo.mYSize;
  // As MyTHPYuv2RgbTextureSetup's.
  GXInitTexObj(&t.y, texture.Y(), width, height, GX_TF_I8, GX_CLAMP, GX_CLAMP, FALSE);
  GXInitTexObjLOD(&t.y, GX_NEAR, GX_NEAR, 0.f, 0.f, 0.f, FALSE, FALSE, GX_ANISO_1);
  GXInitTexObj(&t.u, texture.U(), width / 2, height / 2, GX_TF_I8, GX_CLAMP, GX_CLAMP, FALSE);
  GXInitTexObjLOD(&t.u, GX_NEAR, GX_NEAR, 0.f, 0.f, 0.f, FALSE, FALSE, GX_ANISO_1);
  GXInitTexObj(&t.v, texture.V(), static_cast< s16 >(width / 2), height / 2, GX_TF_I8, GX_CLAMP, GX_CLAMP,
               FALSE);
  GXInitTexObjLOD(&t.v, GX_NEAR, GX_NEAR, 0.f, 0.f, 0.f, FALSE, FALSE, GX_ANISO_1);
  t.made = true;
}

void CMoviePlayer::PortRenameSlotTextures(int slot) {
  SPortSlotTextures& t = xPortTextures[slot];
  if (!t.made) {
    return;
  }
  // GXInitTexObjData makes a new version for a pointer other than the last: none, then the plane.
  CTHPTextureSet& texture = x80_textures[slot];
  GXInitTexObjData(&t.y, nullptr);
  GXInitTexObjData(&t.y, texture.Y());
  GXInitTexObjData(&t.u, nullptr);
  GXInitTexObjData(&t.u, texture.U());
  GXInitTexObjData(&t.v, nullptr);
  GXInitTexObjData(&t.v, texture.V());
}

void CMoviePlayer::PortDestroySlotTextures() {
  for (int i = 0; i < kPortSlots; ++i) {
    SPortSlotTextures& t = xPortTextures[i];
    if (t.made) {
      GXDestroyTexObj(&t.y);
      GXDestroyTexObj(&t.u);
      GXDestroyTexObj(&t.v);
      t.made = false;
    }
  }
}

void CMoviePlayer::PortTakeStats(SPortStats& out) {
  out = sPortStats;
  sPortStats = SPortStats();
}

void CMoviePlayer::PortDecodeJob(void* data) {
  PORT_ZONE_TIMED("movie: THP video decode (a background or movie lane)");
  const SPortDecode& decode = *static_cast< const SPortDecode* >(data);
  THPVideoDecodeBounded(decode.bytes.data(), decode.size, decode.y, decode.u, decode.v, decode.width,
                        decode.height);
}
#endif

extern "C" uintptr_t AIPortGetDMAStartAddr(void);

void CMoviePlayer::StaticMyAudioCallback() {
  if (sAudioPlayer != nullptr && sAudioPlayer->xf4_26_hasAudio) {
    // The SDK's AIGetDMAStartAddr truncates the port's 64-bit DMA pointer to
    // u32; use the full pointer so MixAudio does not read from a bogus address.
    curAudioBuffer = reinterpret_cast< const short* >(AIPortGetDMAStartAddr());
    soundBufferIndex ^= 1;
    short* buffer = soundBuffer[soundBufferIndex];
    AIInitDMA(reinterpret_cast< uintptr_t >(buffer), sizeof(soundBuffer[0]));
    const BOOL interrupts = OSEnableInterrupts();
    if (curAudioBuffer != nullptr) {
      DCInvalidateRange(const_cast< short* >(curAudioBuffer), sizeof(soundBuffer[0]));
    }
    sAudioPlayer->MixAudio(buffer, curAudioBuffer, 160);
    DCFlushRange(buffer, sizeof(soundBuffer[0]));
    OSRestoreInterrupts(interrupts);
  }
}

void CMoviePlayer::MixAudio(short* out, const short* in, unsigned long samples) {
  const short* input = in;
  if (xd4_audioSlot == -1) {
    if (in != nullptr) {
      memcpy(out, in, samples * 4);
    } else {
      memset(out, 0, samples * 4);
    }
    return;
  }
  const uchar volume = rstl::min_val(127, sSfxVolume * 100 >> 7);
  const ushort attenuation =
      sAudioEnabled ? static_cast< ushort >(CAudioSys::GetScaledVolume(volume)) : 0;
  for (int frame = 0; samples != 0 && frame < 3; ++frame) {
    CTHPTextureSet& texture = x80_textures[xd4_audioSlot];
    uint count = texture.GetAudioSamples() - texture.GetAudioSamplesConsumed();
    if (count > samples) {
      count = samples;
    } else {
      if (++xd4_audioSlot == x80_textures.size()) {
        xd4_audioSlot = 0;
      }
    }
    const uint consumed = texture.GetAudioSamplesConsumed();
    const short* audio = static_cast< short* >(texture.Audio()) + consumed * 2;
    texture.SetAudioSamplesConsumed(count + consumed);
    if (in != nullptr) {
      for (uint i = 0; i < count * 2; ++i) {
        int sample = *input + ((attenuation * *audio) >> 15);
        if (sample < -32768) {
          sample = -32768;
        } else if (sample > 32767) {
          sample = 32767;
        }
        *out = sample;
        ++out;
        ++input;
        ++audio;
      }
    } else {
      for (uint i = 0; i < count * 2; ++i) {
        int sample = (attenuation * *audio) >> 15;
        if (sample < -32768) {
          sample = -32768;
        } else if (sample > 32767) {
          sample = 32767;
        }
        *out = sample;
        ++out;
        ++audio;
      }
    }
    samples -= count;
  }
  if (samples != 0) {
    if (in != nullptr) {
      memcpy(out, input, samples * 4);
    } else {
      memset(out, 0, samples * 4);
    }
  }
}

void CMoviePlayer::VerifyCallbackStatus() {
  if (sNumReferences > 0) {
    CStaticAudioPlayer::RunDMACallback(StaticMyAudioCallback);
  } else {
    CStaticAudioPlayer::CancelDMACallback(StaticMyAudioCallback);
  }
}

uint CMoviePlayer::GetWidth() const { return x6c_videoInfo.mXSize; }

uint CMoviePlayer::GetHeight() const { return x6c_videoInfo.mYSize; }

#ifdef TARGET_PC
void CMoviePlayer::PortGetMargins(int vpWidth, int vpHeight, int& xMargin, int& yMargin) const {
  const int width = static_cast< int >(x6c_videoInfo.mXSize);
  const int height = static_cast< int >(x6c_videoInfo.mYSize);
  if ((width == 640 && height == 480) || width <= 0 || height <= 0 || vpWidth <= 0 || vpHeight <= 0) {
    xMargin = (width - vpWidth) / 2;
    yMargin = (height - vpHeight) / 2;
    // Narrower than the movie's own 4:3 (a 640x480 viewport is 4:3): draw it at the viewport's
    // width, centred, rather than at 640 wide, which crops it.
    if (width > 0 && height > 0 && vpWidth > 0 && vpHeight > 0 && vpWidth * height < vpHeight * width) {
      const int drawnHeight = vpWidth * height / width;
      xMargin = 0;
      yMargin = (drawnHeight - vpHeight) / 2;
    }
    return;
  }
  // The 4:3 mode shows its 640x448 at 4:3; the wider ones have square pixels.
  const float view = PortDebug::AspectMode() == PortDebug::kAspect_4_3
                         ? 4.f / 3.f
                         : static_cast< float >(vpWidth) / static_cast< float >(vpHeight);
  // Trilogy's 640x448 movies are anamorphic 16:9 (the Wii front end's and its re-encoded
  // endings); drawn with square pixels they come out squeezed.
  const bool anamorphic = width == 640 && height == 448 && PortDisc::IsTrilogy(PortDisc::Current());
  const float movie =
      anamorphic ? 16.f / 9.f : static_cast< float >(width) / static_cast< float >(height);
  int drawnWidth = vpWidth;
  int drawnHeight = vpHeight;
  if (movie > view) {
    drawnHeight = static_cast< int >(static_cast< float >(vpHeight) * view / movie + 0.5f);
  } else {
    drawnWidth = static_cast< int >(static_cast< float >(vpWidth) * movie / view + 0.5f);
  }
  xMargin = (drawnWidth - vpWidth) / 2;
  yMargin = (drawnHeight - vpHeight) / 2;
}
#endif

void CMoviePlayer::SetAudioEnabled(bool enabled) { sAudioEnabled = enabled; }

bool CMoviePlayer::GetAudioEnabled() { return sAudioEnabled; }

void CMoviePlayer::SetSfxVolume(uchar volume) { sSfxVolume = rstl::min_val(uchar(127), volume); }
