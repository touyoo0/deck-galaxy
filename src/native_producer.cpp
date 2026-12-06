#include "native_producer.h"

#if defined(RG_HAS_SDLGPU)

#include <algorithm>
#include <array>
#include <deque>
#include <atomic>
#include <map>
#include <set>
#include <string>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "gfx/native/native_pipeline.h"
#define XXH_INLINE_ALL
#include "gfx/backends/sdlgpu/xxhash.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt8.h"
#include "runtime/gs/gs_types.h"
#include "native_effect.h"
#include "draw_state_mirror.h"
#include "flip_pacing.h"
#include "runtime/ps2_savestate.h"

#include <cmath>
#include <cstring>
#include <cstdio>
#include <limits>
#if defined(__AVX2__)
#include <immintrin.h>
#endif
#include <cstdlib>

namespace rg::nativeproducer
{
namespace
{
namespace native = dq8::gfx::native;

constexpr uint32_t kCT32 = 0x00u, kCT24 = 0x01u, kCT16 = 0x02u, kCT16S = 0x0Au, kT8 = 0x13u, kT4 = 0x14u;

struct Counts
{
    uint64_t levels = 0, texturesNew = 0, texturesKnown = 0, texturesResent = 0;
    uint64_t refusedFormat = 0, refusedBytes = 0, refusedLayout = 0;
    uint64_t palettesNew = 0, palettesKnown = 0, palettesRefused = 0;
    uint64_t targetsNew = 0, targetsAuto = 0, targetsGrown = 0, texturesOverTargets = 0;
    uint64_t bytesHashed = 0;
    uint64_t withheldTextures = 0, withheldPalettes = 0, withheldBytes = 0;
    uint64_t passedNotProduced = 0, split = 0, continuedInPacket = 0;
    // Step 4a: VU1 meshes made mesh draws.
    uint64_t meshes = 0, meshesNoState = 0, meshesSplit = 0, meshesWhole = 0, camerasNew = 0;
    uint64_t materialKnown = 0, textureMiss = 0, textureMissPsm = 0, textureMissTarget = 0, paletteMiss = 0, targetMiss = 0;
    uint64_t unknownBlend = 0, unknownClamp = 0, unknownWriteMask = 0, unknownOther = 0;
    uint64_t triangles = 0, trianglesSkipped = 0;
    // Step 5a's survey.
    uint64_t effects[8] = {}; // by command (kSprites ... kComposite, the rest last)
    uint64_t effectOps = 0, opsIntoScene = 0, opsIntoDeclared = 0, opsIntoUndeclared = 0;
    uint64_t opsFromNothing = 0, opsFromTarget = 0, opsFromTexture = 0, opsFromUnknown = 0, opsFromLayer = 0;
    // Step 5b: 2D pieces and effects made window-space mesh draws, and why not.
    uint64_t pieces = 0, piecesMade = 0, piecesNoState = 0, piecesNoTarget = 0, piecesNoSource = 0;
    uint64_t piecesFogged = 0, piecesFromTarget = 0, piecesSubTarget = 0, piecesCt24 = 0;
    uint64_t effectsMade = 0, effectsRefused = 0, opsMade = 0, opsNoTarget = 0, opsNoSource = 0, opsLayer = 0;
    uint64_t opsGreenToAlpha = 0, opsFeedback = 0, opsDepth = 0, opsTrailSkipped = 0, outlinesMade = 0;
    // Step 5c: object layers.
    uint64_t layersRouted = 0, drawsRouted = 0, tailsMade = 0, tailsBack = 0, tailsEmpty = 0;
    // Step 6: host uploads nobody took, kept as images (hostUpload).
    uint64_t hostUploads = 0, hostRefused = 0, hostBytes = 0, hostTexturesNew = 0, hostTexturesKnown = 0;
    uint64_t hostPalettes = 0, hostReadsRefused = 0;
    // Narrow views: a buffer drawn or read narrower than its target.
    uint64_t viewsNew = 0, viewWrites = 0, viewReads = 0;
    // Stale records made again from what was sent (replaceUpload).
    uint64_t palettesReplaced = 0, texturesReplaced = 0;
    uint64_t copiesMirrored = 0, copiesOtherFormat = 0, copiesNoSource = 0, copiesNoDestination = 0;
};

struct State
{
    std::mutex mutex;
    // Content (hash and shape) to id, and back, for what the renderer holds.
    std::unordered_map<uint64_t, native::Id> textureIds, paletteIds;
    std::unordered_map<native::Id, uint64_t> textureKeys;
    native::Id nextTexture = 1u, nextPalette = 1u, nextTarget = kSceneTarget + 1u;
    // The game's addresses to ids (step 4's lookups).
    std::unordered_map<uint32_t, std::pair<uint32_t, native::Id>> textureAt; // tbp -> (psm, id)
    std::unordered_map<uint32_t, native::Id> paletteAt;                       // cbp -> id
    std::unordered_map<uint32_t, native::Id> targetAt;                        // base -> id
    std::map<uint32_t, native::Target> targets;                               // base -> as declared
    std::unordered_map<uint32_t, native::Id> depthAt;                         // ZBUF base -> id
    std::unordered_map<uint64_t, native::Id> cameraIds;                       // matrices' hash -> id
    native::Id nextCamera = 1u;
    native::Id lastCamera = 0u; // the newest 3D draw's, for 2D draws that test depth
    // Step 5c: while an object is routed, the draws into `routeBase` go to
    // the layer of its own (`layer`, one target reused: each object's tail
    // is drawn from it, in order, before the next is routed).
    bool routing = false;
    uint32_t routeBase = 0u;
    native::Id layer = 0u;
    uint16_t layerWidth = 0u, layerHeight = 0u;
    int32_t layerBox[4] = {}; // the routed object's, x1 and y1 exclusive
    // Its viewport's depth row (z' = v22 z + v32 w), for depth read back
    // (step 7b). Keeps the widest GS Z span (largest |v22|) seen on this flip
    // so a distant-layer camera does not overwrite the main camera's mapping.
    float lastDepthScale = 0.0f, lastDepthOffset = 0.0f;
    uint64_t depthScaleFlip = 0u;
    uint64_t depthReads = 0u, depthAnswered = 0u, depthNoTarget = 0u;
    uint32_t sceneBase = 0u;
    bool sceneBaseKnown = false;
    // Uploads made into records, in the game's order, for takeProduced.
    struct Produced
    {
        uint32_t dbp, dbw, dpsm, width, height;
        bool palette;
        uint32_t key, psm; // the texture's TBP and format, or the palette's CBP
        native::Id id;
        uint64_t hash; // imageHash of the guest memory it was made from
        uint32_t bytes;
    };
    // What GS memory holds as the VIF1 thread sends it on, in the stream's
    // order (takeProduced): the game thread's tables above run a frame of
    // uploads ahead, and the game reuses its texture addresses within one.
    std::unordered_map<uint32_t, std::pair<uint32_t, native::Id>> residentTexture; // tbp -> (psm, id)
    std::unordered_map<uint32_t, native::Id> residentPalette;                       // cbp -> id
    // When each address was last written, in the stream's order: uploaded
    // (a texture's TBP) or drawn into (a target's base).
    uint64_t sequence = 0u;
    std::unordered_map<uint32_t, uint64_t> uploadedSeq, drawnSeq;
    std::deque<Produced> produced;
    // When the VIF1 thread last took a produced texture (by TBP) or palette
    // (by CBP), against a host image's (step 6).
    std::unordered_map<uint32_t, uint64_t> takenSeq, takenPaletteSeq;
    // Step 6: what host uploads nobody took left in GS memory, one linear
    // image per base and format (the upload's pixels, rows of the buffer
    // width; a byte a texel for the 8- and 4-bit formats), read back by
    // draws of that format and buffer width: as the GS reads what it was
    // written with, no address swizzle is needed.
    struct HostImage
    {
        uint32_t dbw = 1u, psm = 0u, height = 0u;
        std::vector<uint8_t> pixels;
        uint64_t seq = 0u, version = 0u;
    };
    std::map<std::pair<uint32_t, uint32_t>, HostImage> hostImages; // (base, psm)
    // The record last made of an image, by its read (TBP, PSM, TW, TH; or
    // CBP, CPSM, entries), and the image's version then.
    struct HostRecord
    {
        uint64_t version = 0u;
        native::Id id = 0u;
    };
    std::unordered_map<uint64_t, HostRecord> hostTextures, hostPalettes;
    std::set<uint32_t> copiedTo; // local copies' destinations (logged reads)
    // A buffer the game also draws into at a narrower buffer width than its
    // target was declared at (an effect building a 64x64 texture in the
    // corner of a full-screen buffer, then sampling it at that width): a
    // target of its own, by base and width (viewKey), so the full-screen
    // draws do not cover it. Not modelled: a read at one width of what was
    // drawn at another, which the GS's pages fold.
    std::unordered_map<uint32_t, native::Target> views;          // viewKey -> as declared
    std::unordered_map<uint32_t, std::vector<uint32_t>> viewWidths; // base -> widths with a view
    // RG_NATIVE_TEXTURE_DUMP: the records' contents kept, to write out.
    struct Kept
    {
        std::shared_ptr<std::vector<uint8_t>> data;
        uint32_t width = 0u, height = 0u;
        bool indexed = false;
        native::Id palette = 0u; // the record's own, for one sent again
    };
    std::unordered_map<native::Id, Kept> keptTextures, keptPalettes;
    // Every live texture record's texels (a byte a texel, or RGBA8), for
    // local copies (mirrorCopy) and for a record the renderer evicted that
    // GS memory still holds (forgetEvicted sends it again); forgotten with
    // the renderer's other evictions.
    std::unordered_map<native::Id, Kept> texels;
    // Every palette's colours (Rgba8 each, in index order) and every depth
    // target's declaration, kept for the save states: the renderer holds the
    // palettes and targets, the producer cannot ask it for them back.
    std::unordered_map<native::Id, std::shared_ptr<std::vector<uint8_t>>> paletteColors;
    std::unordered_map<native::Id, native::Target> depthRecords;
    std::set<uint64_t> dumped;
    Counts counts, reported;
    bool statsSet = false;
};
// RG_NATIVE_TEXTURE_DUMP=tbp,tbp (hex): the textures 2D pieces read there,
// written to build/run/texdump as PPM (colour, and alpha beside it).
const std::vector<uint32_t> &dumpBases()
{
    static const std::vector<uint32_t> bases = [] {
        std::vector<uint32_t> out;
        const char *v = std::getenv("RG_NATIVE_TEXTURE_DUMP");
        while (v && *v)
        {
            char *end = nullptr;
            out.push_back(static_cast<uint32_t>(std::strtoul(v, &end, 16)));
            v = (end && *end == ',') ? end + 1 : nullptr;
        }
        return out;
    }();
    return bases;
}
bool dumpingTextures()
{
    return !dumpBases().empty();
}
// The flip after `touch build/run/dump-now` (0: none yet), whose 2D pieces
// and meshes are logged; it also asks the renderer for its side of that
// frame (build/run/dump-gpu). Checked once a flip.
State &state();
std::string holdingAt(State &s, uint32_t base);
uint64_t triggeredDumpFlip()
{
    static uint64_t checked = 0u, triggered = 0u;
    const uint64_t flip = rg::graphics::guestFlips();
    if (flip != checked)
    {
        checked = flip;
        if (std::remove("build/run/dump-now") == 0)
        {
            triggered = flip + 1u;
            if (FILE *f = std::fopen("build/run/dump-gpu", "w"))
                std::fclose(f);
            std::fprintf(stderr, "[piece-dump] dumping flip %llu\n", (unsigned long long)triggered);
            for (const auto &[base, t] : state().targets)
                std::fprintf(stderr, "[target-map] base %04x -> target %u %ux%u role %d; holds:%s\n", base, t.id,
                             t.width, t.height, int(t.role), holdingAt(state(), base).c_str());
        }
    }
    return triggered;
}
State &state()
{
    static State instance;
    return instance;
}

// The identity of an image's bytes, never 0 (XXH3-64, SIMD-accelerated).
uint64_t imageHash(const uint8_t *at, size_t size)
{
    return XXH3_64bits(at, size) | 1u;
}

uint64_t keyOf(uint64_t hash, uint32_t a, uint32_t b, uint32_t c)
{
    uint64_t k = hash ^ (uint64_t(a) * 0x9E3779B97F4A7C15ull);
    k ^= (uint64_t(b) << 21) * 0xC2B2AE3D27D4EB4Full;
    k ^= (uint64_t(c) << 42) * 0x165667B19E3779F9ull;
    return k ? k : 1u;
}

std::string statsLine()
{
    State &s = state();
    std::lock_guard lock(s.mutex);
    const Counts &n = s.counts, &r = s.reported;
    const auto d = [](uint64_t a, uint64_t b) { return std::to_string(a - b); };
    std::string line = "[native-producer] texture levels " + d(n.levels, r.levels) + ": new " +
                       d(n.texturesNew, r.texturesNew) + ", known " + d(n.texturesKnown, r.texturesKnown) +
                       ", resent " + d(n.texturesResent, r.texturesResent) + ", refused: format " + d(n.refusedFormat, r.refusedFormat) + ", bytes " +
                       d(n.refusedBytes, r.refusedBytes) + ", layout " + d(n.refusedLayout, r.refusedLayout) +
                       " | palettes new " + d(n.palettesNew, r.palettesNew) + ", known " +
                       d(n.palettesKnown, r.palettesKnown) + ", refused " + d(n.palettesRefused, r.palettesRefused) +
                       " | targets new " + d(n.targetsNew, r.targetsNew) + " (undeclared, from their draws " +
                       d(n.targetsAuto, r.targetsAuto) + "; grown to their draws " +
                       d(n.targetsGrown, r.targetsGrown) + ") | hashed " +
                       std::to_string((n.bytesHashed - r.bytesHashed) >> 10) + " KiB" +
                       " | meshes " + d(n.meshes, r.meshes) + ": no draw state " +
                       d(n.meshesNoState, r.meshesNoState) + ", camera and model " + d(n.meshesSplit, r.meshesSplit) +
                       ", whole matrix (model check failed) " + d(n.meshesWhole, r.meshesWhole) + ", cameras new " +
                       d(n.camerasNew, r.camerasNew) + ", material known " + d(n.materialKnown, r.materialKnown) +
                       " (misses: texture " + d(n.textureMiss, r.textureMiss) + " [another format there " +
                       d(n.textureMissPsm, r.textureMissPsm) + ", a render target there " +
                       d(n.textureMissTarget, r.textureMissTarget) + "], palette " +
                       d(n.paletteMiss, r.paletteMiss) + ", target " + d(n.targetMiss, r.targetMiss) +
                       "; unknown: blend " + d(n.unknownBlend, r.unknownBlend) + ", clamp " +
                       d(n.unknownClamp, r.unknownClamp) + ", write mask " + d(n.unknownWriteMask, r.unknownWriteMask) +
                       ", other " + d(n.unknownOther, r.unknownOther) + "), triangles " +
                       d(n.triangles, r.triangles) + " (skipped " + d(n.trianglesSkipped, r.trianglesSkipped) + ")" +
                       " | to the GS: effects " + d(n.effects[0], r.effects[0]) + " sprites, " +
                       d(n.effects[1], r.effects[1]) + " route, " + d(n.effects[2], r.effects[2]) + " route end, " +
                       d(n.effects[3], r.effects[3]) + " object tail, " + d(n.effects[4], r.effects[4]) +
                       " composite, " + d(n.effects[7], r.effects[7]) + " other; ops " + d(n.effectOps, r.effectOps) +
                       " into scene " + d(n.opsIntoScene, r.opsIntoScene) + " / declared " +
                       d(n.opsIntoDeclared, r.opsIntoDeclared) + " / undeclared " +
                       d(n.opsIntoUndeclared, r.opsIntoUndeclared) + ", from nothing " +
                       d(n.opsFromNothing, r.opsFromNothing) + " / a target " + d(n.opsFromTarget, r.opsFromTarget) +
                       " / a texture " + d(n.opsFromTexture, r.opsFromTexture) + " / a layer " +
                       d(n.opsFromLayer, r.opsFromLayer) + " / unknown " + d(n.opsFromUnknown, r.opsFromUnknown) +
                       " | sampled a texture uploaded over a target " +
                       d(n.texturesOverTargets, r.texturesOverTargets) + " | 2D pieces " + d(n.pieces, r.pieces) + ": made " + d(n.piecesMade, r.piecesMade) +
                       " (from a target " + d(n.piecesFromTarget, r.piecesFromTarget) + ", as CT24 " +
                       d(n.piecesCt24, r.piecesCt24) + ", fogged " +
                       d(n.piecesFogged, r.piecesFogged) + "), to the GS: no state " +
                       d(n.piecesNoState, r.piecesNoState) + ", target not declared " +
                       d(n.piecesNoTarget, r.piecesNoTarget) + ", source unknown " +
                       d(n.piecesNoSource, r.piecesNoSource) + " (inside a target " +
                       d(n.piecesSubTarget, r.piecesSubTarget) + ") | effects made " +
                       d(n.effectsMade, r.effectsMade) + " (" + d(n.opsMade, r.opsMade) + " ops, " +
                       d(n.opsDepth, r.opsDepth) + " depth tested), to the GS " +
                       d(n.effectsRefused, r.effectsRefused) + ": an op into an undeclared buffer " +
                       d(n.opsNoTarget, r.opsNoTarget) + ", from an unknown one " + d(n.opsNoSource, r.opsNoSource) +
                       ", from an object layer " + d(n.opsLayer, r.opsLayer) + "; made green to alpha " +
                       d(n.opsGreenToAlpha, r.opsGreenToAlpha) + ", made reading their own target " +
                       d(n.opsFeedback, r.opsFeedback) +
                       " | withheld from the GS: textures " + d(n.withheldTextures, r.withheldTextures) +
                       ", palettes " + d(n.withheldPalettes, r.withheldPalettes) + " (" +
                       std::to_string((n.withheldBytes - r.withheldBytes) >> 10) + " KiB); uploads sent on (no record) " +
                       d(n.passedNotProduced, r.passedNotProduced) + "; A+D blocks split (other registers kept) " +
                       d(n.split, r.split) + "; image continued in a packet " +
                       d(n.continuedInPacket, r.continuedInPacket) + " | object layers: routed " +
                       d(n.layersRouted, r.layersRouted) + " (" + d(n.drawsRouted, r.drawsRouted) +
                       " draws), tails made " + d(n.tailsMade, r.tailsMade) + ", put back for packets " +
                       d(n.tailsBack, r.tailsBack) + ", empty " + d(n.tailsEmpty, r.tailsEmpty) +
                       " | host uploads nobody took " + d(n.hostUploads, r.hostUploads) + " (" +
                       std::to_string((n.hostBytes - r.hostBytes) >> 10) + " KiB, refused " +
                       d(n.hostRefused, r.hostRefused) + "): textures made " +
                       d(n.hostTexturesNew, r.hostTexturesNew) + ", known " +
                       d(n.hostTexturesKnown, r.hostTexturesKnown) + ", palettes " +
                       d(n.hostPalettes, r.hostPalettes) + ", reads refused " +
                       d(n.hostReadsRefused, r.hostReadsRefused) +
                       " | stale records made again: palettes " + d(n.palettesReplaced, r.palettesReplaced) +
                       ", textures " + d(n.texturesReplaced, r.texturesReplaced) + " | local copies mirrored " +
                       d(n.copiesMirrored, r.copiesMirrored) + ", other format " + d(n.copiesOtherFormat, r.copiesOtherFormat) +
                       ", no source " + d(n.copiesNoSource, r.copiesNoSource) + ", no destination " +
                       d(n.copiesNoDestination, r.copiesNoDestination) + " | narrow views new " + d(n.viewsNew, r.viewsNew) + ", draws into them " +
                       d(n.viewWrites, r.viewWrites) + ", reads of them " + d(n.viewReads, r.viewReads) +
                       " | depth reads (all so far) " +
                       std::to_string(s.depthReads) + ": answered " + std::to_string(s.depthAnswered) +
                       ", no depth target there " + std::to_string(s.depthNoTarget);
    s.reported = s.counts;
    return line;
}

// Locked. An upload made into a record (or known as one), for takeProduced.
void noteProduced(State &s, uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t width, uint32_t height, bool palette,
                  uint32_t key, uint32_t psm, native::Id id, uint64_t hash, uint32_t bytes)
{
    // Never sent ones age out; a bound in case the VIF1 thread takes none.
    if (s.produced.size() >= 8192u)
        s.produced.pop_front();
    s.produced.push_back(
        {dbp & 0x3FFFu, std::max(dbw, 1u), dpsm & 0x3Fu, width, height, palette, key, psm, id, hash, bytes});
}

// Locked. Whether a texture record is what GS memory holds at some address,
// for the game thread (textureAt) or the VIF1 thread (residentTexture).
bool textureNamed(const State &s, native::Id id)
{
    for (const auto &[tbp, at] : s.textureAt)
        if (at.second == id)
            return true;
    for (const auto &[tbp, at] : s.residentTexture)
        if (at.second == id)
            return true;
    return false;
}

// Locked. The renderer's evictions (the oldest records past its budget). One
// that GS memory still holds is sent again under the same id, since draws
// keep naming it and its upload may never come again (text, the HUD, an
// area's textures uploaded once); what GS memory holds is bounded by its
// 4 MiB. The rest are forgotten here, so they are made again when uploaded.
void forgetEvicted(State &s)
{
    if (!native::hasEvicted())
        return;
    for (const native::Id id : native::takeEvicted())
    {
        const auto key = s.textureKeys.find(id);
        if (key == s.textureKeys.end())
            continue;
        const auto kept = s.texels.find(id);
        if (kept != s.texels.end() && kept->second.data && textureNamed(s, id))
        {
            native::Texture record;
            record.id = id;
            record.width = static_cast<uint16_t>(kept->second.width);
            record.height = static_cast<uint16_t>(kept->second.height);
            record.format = kept->second.indexed ? native::PixelFormat::Index8 : native::PixelFormat::Rgba8;
            record.palette = kept->second.palette;
            record.texels = kept->second.data;
            native::push(std::move(record));
            ++s.counts.texturesResent;
            continue;
        }
        s.textureIds.erase(key->second);
        s.textureKeys.erase(key);
        if (kept != s.texels.end())
            s.texels.erase(kept);
    }
    if (!s.statsSet)
    {
        native::setProducerStats(&statsLine);
        s.statsSet = true;
    }
}

uint8_t expand5(uint32_t v)
{
    return static_cast<uint8_t>((v & 31u) << 3);
}

// A CT16 texel as RGBA8 with the game's alpha: A set reads as 0x80. (The GS
// takes TEXA's TA1 and TA0 for set and clear; the game's are 0x80 and 0 where
// it uses CT16, not yet read from its TEXA.)
void ct16(uint16_t v, uint8_t *out)
{
    out[0] = expand5(v);
    out[1] = expand5(v >> 5);
    out[2] = expand5(v >> 10);
    out[3] = (v & 0x8000u) ? 0x80u : 0u;
}

// The byte of a pre-swizzled upload each T8 texel is, as the GS's memory
// lays a CT32 rectangle and reads it back as T8 (relative to the base; a
// page is a page in both). Empty: not that layout.
const std::vector<uint32_t> &unswizzle(const TextureLevel &l)
{
    const std::array<uint32_t, 6> shape = {l.transferWidth, l.transferHeight, std::max(l.transferBufferWidth, 1u),
                                           l.width, l.height, std::max(l.bufferWidth, 1u)};
    static std::map<std::array<uint32_t, 6>, std::vector<uint32_t>> maps; // game thread
    auto known = maps.find(shape);
    if (known != maps.end())
        return known->second;
    if (maps.size() >= 256u)
        maps.clear();
    std::vector<uint32_t> &byteOf = maps[shape];
    uint32_t maxWord = 0u;
    for (uint32_t y = 0u; y < shape[1]; ++y)
        for (uint32_t x = 0u; x < shape[0]; ++x)
            maxWord = std::max(maxWord, GSPSMCT32::addrPSMCT32(0u, shape[2], x, y) >> 2u);
    std::vector<uint32_t> pixelOfWord(size_t(maxWord) + 1u, ~0u);
    for (uint32_t y = 0u; y < shape[1]; ++y)
        for (uint32_t x = 0u; x < shape[0]; ++x)
            pixelOfWord[GSPSMCT32::addrPSMCT32(0u, shape[2], x, y) >> 2u] = y * shape[0] + x;
    byteOf.resize(size_t(shape[3]) * shape[4]);
    for (uint32_t y = 0u; y < shape[4]; ++y)
        for (uint32_t x = 0u; x < shape[3]; ++x)
        {
            const uint32_t address = GSPSMT8::addrPSMT8(0u, shape[5], x, y);
            const uint32_t word = address >> 2u;
            if (word >= pixelOfWord.size() || pixelOfWord[word] == ~0u)
            {
                byteOf.clear();
                return byteOf;
            }
            byteOf[size_t(y) * shape[3] + x] = pixelOfWord[word] * 4u + (address & 3u);
        }
    return byteOf;
}
} // namespace

void texture(const TextureLevel &l)
{
    if (!native::enabled())
        return;
    const uint32_t psm = l.psm & 0x3Fu;
    const size_t texels = size_t(l.width) * l.height;
    // What it occupies in EE memory, as sent.
    size_t bytes = 0u;
    if (l.preSwizzled)
        bytes = size_t(l.transferWidth) * l.transferHeight * 4u;
    else if (psm == kCT32)
        bytes = texels * 4u;
    else if (psm == kCT24)
        bytes = texels * 3u;
    else if (psm == kCT16 || psm == kCT16S)
        bytes = texels * 2u;
    else if (psm == kT8)
        bytes = texels;
    else if (psm == kT4)
        bytes = (texels + 1u) / 2u;
    else
    {
        State &s = state();
        std::lock_guard lock(s.mutex);
        forgetEvicted(s);
        ++s.counts.levels;
        ++s.counts.refusedFormat;
        // First sight of each (format, size): which texture the producer drops.
        static std::set<uint64_t> seenRefused;
        if (seenRefused.insert(uint64_t(psm) << 40 | uint64_t(l.width) << 20 | l.height).second)
            std::fprintf(stderr, "[texture-refused] psm %x %ux%u tbp %x cbp %x preSwizzled %d\n", psm, l.width, l.height, l.tbp,
                         l.cbp, l.preSwizzled ? 1 : 0);
        return;
    }
    if (texels == 0u || bytes == 0u || !l.ram || l.ramBytes < bytes || l.width > 4096u || l.height > 4096u)
    {
        State &s = state();
        std::lock_guard lock(s.mutex);
        forgetEvicted(s);
        ++s.counts.levels;
        ++s.counts.refusedBytes;
        return;
    }
    // Hash outside s.mutex so VIF1 does not stall waiting on GameThread.
    const uint64_t hash = imageHash(l.ram, bytes);
    const uint64_t key = keyOf(hash, psm | (l.preSwizzled ? 0x100u : 0u), l.width, l.height);
    State &s = state();
    std::lock_guard lock(s.mutex);
    forgetEvicted(s);
    ++s.counts.levels;
    s.counts.bytesHashed += bytes;
    const native::Id palette = (psm == kT8 || psm == kT4) ? (s.paletteAt.count(l.cbp) ? s.paletteAt[l.cbp] : 0u) : 0u;
    if (const auto known = s.textureIds.find(key); known != s.textureIds.end())
    {
        ++s.counts.texturesKnown;
        s.textureAt[l.tbp] = {psm, known->second};
        noteProduced(s, l.tbp, l.transferBufferWidth, l.transferPsm, l.transferWidth, l.transferHeight, false, l.tbp,
                     psm, known->second, hash, static_cast<uint32_t>(bytes));
        return;
    }
    auto out = std::make_shared<std::vector<uint8_t>>();
    native::Texture record;
    record.width = static_cast<uint16_t>(l.width);
    record.height = static_cast<uint16_t>(l.height);
    record.palette = palette;
    if (psm == kCT32 && !l.preSwizzled)
    {
        record.format = native::PixelFormat::Rgba8;
        out->assign(l.ram, l.ram + bytes);
    }
    else if (psm == kCT16 || psm == kCT16S)
    {
        record.format = native::PixelFormat::Rgba8;
        out->resize(texels * 4u);
        for (size_t i = 0; i < texels; ++i)
            ct16(uint16_t(l.ram[i * 2u] | (l.ram[i * 2u + 1u] << 8)), out->data() + i * 4u);
    }
    else if (psm == kCT24)
    {
        // Packed RGB; the alpha is TEXA's at the draw (materialOf), so any here.
        record.format = native::PixelFormat::Rgba8;
        out->resize(texels * 4u);
        for (size_t i = 0; i < texels; ++i)
        {
            std::memcpy(out->data() + i * 4u, l.ram + i * 3u, 3u);
            (*out)[i * 4u + 3u] = 0xFFu;
        }
    }
    else if (l.preSwizzled)
    {
        const std::vector<uint32_t> &byteOf = unswizzle(l);
        if (byteOf.empty())
        {
            ++s.counts.refusedLayout;
            return;
        }
        record.format = native::PixelFormat::Index8;
        out->resize(texels);
        for (size_t i = 0; i < texels; ++i)
            (*out)[i] = byteOf[i] < bytes ? l.ram[byteOf[i]] : 0u;
    }
    else if (psm == kT8)
    {
        record.format = native::PixelFormat::Index8;
        out->assign(l.ram, l.ram + bytes);
    }
    else // T4: the low nibble first, widened to a byte each
    {
        record.format = native::PixelFormat::Index8;
        out->resize(texels);
        for (size_t i = 0; i < texels; ++i)
            (*out)[i] = (l.ram[i / 2u] >> ((i & 1u) * 4u)) & 0x0Fu;
    }
    record.id = s.nextTexture++;
    if (dumpingTextures())
        s.keptTextures[record.id] = {out, record.width, record.height,
                                     record.format == native::PixelFormat::Index8};
    s.texels[record.id] = {out, record.width, record.height, record.format == native::PixelFormat::Index8,
                           record.palette};
    record.texels = std::move(out);
    s.textureIds[key] = record.id;
    s.textureKeys[record.id] = key;
    s.textureAt[l.tbp] = {psm, record.id};
    noteProduced(s, l.tbp, l.transferBufferWidth, l.transferPsm, l.transferWidth, l.transferHeight, false, l.tbp, psm,
                 record.id, hash, static_cast<uint32_t>(bytes));
    ++s.counts.texturesNew;
    native::push(std::move(record));
}

void palette(const uint8_t *ram, uint32_t ramBytes, uint32_t cbp, uint32_t cpsm, uint32_t entries)
{
    if (!native::enabled())
        return;
    cpsm &= 0x3Fu;
    const bool is16 = cpsm == kCT16 || cpsm == kCT16S;
    const uint32_t bytes = entries * (is16 ? 2u : 4u);
    if (!ram || (entries != 16u && entries != 256u) || (cpsm != kCT32 && !is16) || ramBytes < bytes)
    {
        State &s = state();
        std::lock_guard lock(s.mutex);
        forgetEvicted(s);
        ++s.counts.palettesRefused;
        return;
    }
    const uint64_t hash = imageHash(ram, bytes);
    const uint64_t key = keyOf(hash, cpsm, entries, 0u);
    State &s = state();
    std::lock_guard lock(s.mutex);
    forgetEvicted(s);
    s.counts.bytesHashed += bytes;
    if (const auto known = s.paletteIds.find(key); known != s.paletteIds.end())
    {
        ++s.counts.palettesKnown;
        s.paletteAt[cbp] = known->second;
        noteProduced(s, cbp, 1u, cpsm, entries == 256u ? 16u : 8u, entries == 256u ? 16u : 2u, true, cbp, cpsm,
                     known->second, hash, bytes);
        return;
    }
    auto colors = std::make_shared<std::vector<uint8_t>>(entries * 4u);
    for (uint32_t i = 0; i < entries; ++i)
    {
        // CSM1: a 256-entry palette's entries 8-15 and 16-23 of each 32 are
        // stored swapped.
        const uint32_t at = entries == 256u ? ((i & 0xE7u) | ((i & 0x08u) << 1) | ((i & 0x10u) >> 1)) : i;
        if (is16)
            ct16(uint16_t(ram[at * 2u] | (ram[at * 2u + 1u] << 8)), colors->data() + i * 4u);
        else
            std::copy_n(ram + at * 4u, 4u, colors->data() + i * 4u);
    }
    native::Palette record;
    record.id = s.nextPalette++;
    record.entries = static_cast<uint16_t>(entries);
    if (dumpingTextures())
        s.keptPalettes[record.id] = {colors, record.entries, 1u, false};
    s.paletteColors[record.id] = colors;
    record.colors = std::move(colors);
    s.paletteIds[key] = record.id;
    s.paletteAt[cbp] = record.id;
    noteProduced(s, cbp, 1u, cpsm, entries == 256u ? 16u : 8u, entries == 256u ? 16u : 2u, true, cbp, cpsm,
                 record.id, hash, bytes);
    ++s.counts.palettesNew;
    native::push(std::move(record));
}

namespace
{
// Locked. target()'s declaration; the id.
native::Id declare(State &s, uint32_t base, uint32_t width, uint32_t height, uint32_t psm, int kind)
{
    native::Target record;
    record.role = kind == 1 ? native::TargetRole::SceneColor
                  : kind == 2 ? native::TargetRole::Display
                              : native::TargetRole::Offscreen;
    // The scene is one buffer: the first the game names as its frame.
    // Another named so (CBlur's 02a40 is) is a buffer of its own; sharing
    // the scene's id, a copy into it overwrote the scene.
    if (record.role == native::TargetRole::SceneColor)
    {
        if (!s.sceneBaseKnown)
        {
            s.sceneBase = base;
            s.sceneBaseKnown = true;
        }
        else if (base != s.sceneBase)
            record.role = native::TargetRole::Offscreen;
    }
    // The scene's own buffer, named some other way (a full-screen effect takes
    // the frame it draws into from a descriptor), is still the scene. It got a
    // new id at each such name and the next frame named it back: a new GPU
    // target every frame, never released, and the effect's draws in it lost.
    if (record.role != native::TargetRole::SceneColor && s.sceneBaseKnown && base == s.sceneBase)
        return kSceneTarget;
    record.width = static_cast<uint16_t>(std::min<uint32_t>(width, 4096u));
    record.height = static_cast<uint16_t>(std::min<uint32_t>(height, 4096u));
    record.format = (psm & 0x30u) == 0x30u ? native::PixelFormat::Depth32 : native::PixelFormat::Rgba8;
    auto at = s.targetAt.find(base);
    // A buffer other than the scene is used past the size it is named with
    // (draws below a layer's height): it keeps the largest it was named or
    // drawn at, so it never shrinks.
    if (const auto before = s.targets.find(base);
        before != s.targets.end() && record.role != native::TargetRole::SceneColor &&
        before->second.role != native::TargetRole::SceneColor)
    {
        record.width = std::max(record.width, before->second.width);
        record.height = std::max(record.height, before->second.height);
    }
    if (record.role == native::TargetRole::SceneColor)
        record.id = kSceneTarget;
    else if (at != s.targetAt.end() && at->second != kSceneTarget)
        record.id = at->second;
    else
        record.id = s.nextTarget++;
    const auto before = s.targets.find(base);
    const bool same = before != s.targets.end() && before->second.id == record.id &&
                      before->second.role == record.role && before->second.width == record.width &&
                      before->second.height == record.height && before->second.format == record.format;
    s.targetAt[base] = record.id;
    if (same)
        return record.id;
    s.targets[base] = record;
    ++s.counts.targetsNew;
    native::push(native::Target(record));
    return record.id;
}

// Locked. The target at `base`; one the game never named is declared from
// what draws into it (counted), and one drawn past its size grows to it.
native::Id targetForUnrouted(State &s, uint32_t base, uint32_t width, uint32_t height, uint32_t psm);

// Locked. The layer target, declared at least as large as the routed buffer.
native::Id layerTarget(State &s, uint32_t width, uint32_t height)
{
    if (s.layer == 0u)
        s.layer = s.nextTarget++;
    if (width > s.layerWidth || height > s.layerHeight)
    {
        s.layerWidth = static_cast<uint16_t>(std::min<uint32_t>(std::max<uint32_t>(width, s.layerWidth), 4096u));
        s.layerHeight = static_cast<uint16_t>(std::min<uint32_t>(std::max<uint32_t>(height, s.layerHeight), 4096u));
        native::Target record;
        record.id = s.layer;
        record.role = native::TargetRole::Offscreen;
        record.width = s.layerWidth;
        record.height = s.layerHeight;
        native::push(native::Target(record));
        ++s.counts.targetsNew;
    }
    return s.layer;
}

// Locked. A draw into the buffer at `base`: its target, or the object's
// layer while one is routed there.
native::Id targetFor(State &s, uint32_t base, uint32_t width, uint32_t height, uint32_t psm)
{
    const native::Id id = targetForUnrouted(s, base, width, height, psm);
    if (!s.routing || base != s.routeBase || id == 0u)
        return id;
    ++s.counts.drawsRouted;
    const auto declared = s.targets.find(base);
    return layerTarget(s, declared != s.targets.end() ? declared->second.width : width,
                       declared != s.targets.end() ? declared->second.height : height);
}

native::Id targetForUnrouted(State &s, uint32_t base, uint32_t width, uint32_t height, uint32_t psm)
{
    if (const auto at = s.targetAt.find(base); at != s.targetAt.end())
    {
        const auto declared = s.targets.find(base);
        if (declared != s.targets.end() && declared->second.role != native::TargetRole::SceneColor &&
            (width > declared->second.width || height > declared->second.height))
        {
            ++s.counts.targetsGrown;
            const int kind = declared->second.role == native::TargetRole::Display ? 2 : 0;
            return declare(s, base, std::max<uint32_t>(width, declared->second.width),
                           std::max<uint32_t>(height, declared->second.height), psm, kind);
        }
        return at->second;
    }
    if (width == 0u || height == 0u)
        return 0u;
    ++s.counts.targetsAuto;
    return declare(s, base, width, height, psm, 0);
}
uint32_t viewKey(uint32_t base, uint32_t fbw)
{
    return 0x80000000u | (std::min(std::max(fbw, 1u), 63u) << 16) | (base & 0xFFFFu);
}

// Locked. A draw or read at `base` with buffer width `fbw` (64-pixel
// units) narrower than the base's target: one for a view (State::views).
bool narrow(State &s, uint32_t base, uint32_t fbw)
{
    const auto t = s.targets.find(base);
    return t != s.targets.end() && t->second.role != native::TargetRole::SceneColor &&
           std::max(fbw, 1u) * 64u < t->second.width;
}

// Locked. The view at (base, fbw), declared, or grown to `width` x `height`.
native::Id viewTarget(State &s, uint32_t base, uint32_t fbw, uint32_t width, uint32_t height)
{
    fbw = std::max(fbw, 1u);
    width = std::min(std::min(width, fbw * 64u), 4096u);
    height = std::min(std::max(height, 1u), 4096u);
    native::Target &v = s.views[viewKey(base, fbw)];
    if (v.id != 0u && width <= v.width && height <= v.height)
        return v.id;
    if (v.id == 0u)
    {
        v.id = s.nextTarget++;
        s.viewWidths[base].push_back(fbw);
        ++s.counts.viewsNew;
    }
    v.role = native::TargetRole::Offscreen;
    v.format = native::PixelFormat::Rgba8;
    v.width = static_cast<uint16_t>(std::max<uint32_t>(width, v.width));
    v.height = static_cast<uint16_t>(std::max<uint32_t>(height, v.height));
    native::push(native::Target(v));
    return v.id;
}
} // namespace

void target(uint32_t base, uint32_t bufferWidth, uint32_t width, uint32_t height, uint32_t psm, int kind)
{
    if (!native::enabled() || width == 0u || height == 0u)
        return;
    State &s = state();
    std::lock_guard lock(s.mutex);
    (void)bufferWidth;
    declare(s, base, width, height, psm, kind);
}

bool popProduced(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t width, uint32_t height, TakenProduced &out)
{
    if (!native::enabled())
        return false;
    State &s = state();
    std::lock_guard lock(s.mutex);
    constexpr size_t kLookahead = 64u;
    const size_t limit = std::min(s.produced.size(), kLookahead);
    for (size_t i = 0; i < limit; ++i)
    {
        const State::Produced &p = s.produced[i];
        if (p.dbp == (dbp & 0x3FFFu) && p.dbw == std::max(dbw, 1u) && p.dpsm == (dpsm & 0x3Fu) && p.width == width &&
            p.height == height)
        {
            out.palette = p.palette;
            out.key = p.key;
            out.psm = p.psm;
            out.id = p.id;
            out.hash = p.hash;
            out.bytes = p.bytes;
            // The ones before it were never sent (docs/NATIVE-PIPELINE.md
            // step 6, "produced levels never taken"): the first few, by shape.
            static uint32_t told = 0u;
            for (size_t j = 0; j < i && told < 8u; ++j, ++told)
            {
                const State::Produced &q = s.produced[j];
                std::fprintf(stderr,
                             "[native-producer] produced, never taken: DBP %04x DBW %u DPSM %02x %ux%u%s; the next "
                             "taken: DBP %04x DBW %u DPSM %02x %ux%u\n",
                             q.dbp, q.dbw, q.dpsm, q.width, q.height, q.palette ? " (palette)" : "", p.dbp, p.dbw,
                             p.dpsm, p.width, p.height);
            }
            s.produced.erase(s.produced.begin(), s.produced.begin() + static_cast<std::ptrdiff_t>(i) + 1);
            return true;
        }
    }
    return false;
}

void applyProduced(const TakenProduced &taken)
{
    if (!native::enabled())
        return;
    State &s = state();
    std::lock_guard lock(s.mutex);
    if (taken.palette)
    {
        s.residentPalette[taken.key] = taken.id;
        s.takenPaletteSeq[taken.key] = ++s.sequence;
    }
    else
    {
        s.residentTexture[taken.key] = {taken.psm, taken.id};
        s.uploadedSeq[taken.key] = s.takenSeq[taken.key] = ++s.sequence;
    }
}

bool takeProduced(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t width, uint32_t height, bool &palette,
                  uint64_t &hash, uint32_t &bytes)
{
    TakenProduced taken;
    if (!popProduced(dbp, dbw, dpsm, width, height, taken))
        return false;
    applyProduced(taken);
    palette = taken.palette;
    hash = taken.hash;
    bytes = taken.bytes;
    return true;
}

void replaceUpload(bool palette, uint32_t dbp, uint32_t dpsm, uint32_t width, uint32_t height, const uint8_t *data,
                   uint32_t bytes)
{
    if (!native::enabled() || !data)
        return;
    State &s = state();
    std::lock_guard lock(s.mutex);
    forgetEvicted(s);
    dpsm &= 0x3Fu;
    const uint64_t hash = imageHash(data, bytes);
    if (palette)
    {
        const uint32_t entries = width * height;
        const bool is16 = dpsm == kCT16 || dpsm == kCT16S;
        if ((entries != 16u && entries != 256u) || (dpsm != kCT32 && !is16) || bytes < entries * (is16 ? 2u : 4u))
            return;
        const uint64_t key = keyOf(hash, dpsm, entries, 0u);
        native::Id id = 0u;
        if (const auto known = s.paletteIds.find(key); known != s.paletteIds.end())
            id = known->second;
        else
        {
            auto colors = std::make_shared<std::vector<uint8_t>>(entries * 4u);
            for (uint32_t i = 0; i < entries; ++i)
            {
                const uint32_t at = entries == 256u ? ((i & 0xE7u) | ((i & 0x08u) << 1) | ((i & 0x10u) >> 1)) : i;
                if (is16)
                    ct16(uint16_t(data[at * 2u] | (data[at * 2u + 1u] << 8)), colors->data() + i * 4u);
                else
                    std::copy_n(data + at * 4u, 4u, colors->data() + i * 4u);
            }
            native::Palette record;
            record.id = id = s.nextPalette++;
            record.entries = static_cast<uint16_t>(entries);
            if (dumpingTextures())
                s.keptPalettes[record.id] = {colors, record.entries, 1u, false};
            s.paletteColors[record.id] = colors;
            record.colors = std::move(colors);
            s.paletteIds[key] = record.id;
            native::push(std::move(record));
        }
        s.residentPalette[dbp] = id;
        s.takenPaletteSeq[dbp] = ++s.sequence;
        ++s.counts.palettesReplaced;
        return;
    }
    // A texture: only one sent as the format it is read in (not pre-swizzled).
    const auto resident = s.residentTexture.find(dbp);
    if (resident == s.residentTexture.end() || resident->second.first != dpsm)
        return;
    const size_t texels = size_t(width) * height;
    native::Texture record;
    auto out = std::make_shared<std::vector<uint8_t>>();
    if (dpsm == kCT32 && bytes >= texels * 4u)
    {
        record.format = native::PixelFormat::Rgba8;
        out->assign(data, data + texels * 4u);
    }
    else if ((dpsm == kCT16 || dpsm == kCT16S) && bytes >= texels * 2u)
    {
        record.format = native::PixelFormat::Rgba8;
        out->resize(texels * 4u);
        for (size_t i = 0; i < texels; ++i)
            ct16(uint16_t(data[i * 2u] | (data[i * 2u + 1u] << 8)), out->data() + i * 4u);
    }
    else if (dpsm == kT8 && bytes >= texels)
    {
        record.format = native::PixelFormat::Index8;
        out->assign(data, data + texels);
    }
    else if (dpsm == kT4 && bytes >= (texels + 1u) / 2u)
    {
        record.format = native::PixelFormat::Index8;
        out->resize(texels);
        for (size_t i = 0; i < texels; ++i)
            (*out)[i] = (data[i / 2u] >> ((i & 1u) * 4u)) & 0x0Fu;
    }
    else
        return;
    const uint64_t key = keyOf(hash, dpsm, width, height);
    native::Id id = 0u;
    if (const auto known = s.textureIds.find(key); known != s.textureIds.end())
        id = known->second;
    else
    {
        record.width = static_cast<uint16_t>(width);
        record.height = static_cast<uint16_t>(height);
        record.id = id = s.nextTexture++;
        if (dumpingTextures())
            s.keptTextures[record.id] = {out, record.width, record.height,
                                         record.format == native::PixelFormat::Index8};
        s.texels[record.id] = {out, record.width, record.height, record.format == native::PixelFormat::Index8};
        record.texels = std::move(out);
        s.textureIds[key] = record.id;
        s.textureKeys[record.id] = key;
        native::push(std::move(record));
    }
    resident->second.second = id;
    s.uploadedSeq[dbp] = s.takenSeq[dbp] = ++s.sequence;
    ++s.counts.texturesReplaced;
}

void noteWithheld(bool palette, uint32_t imageBytes)
{
    State &s = state();
    std::lock_guard lock(s.mutex);
    ++(palette ? s.counts.withheldPalettes : s.counts.withheldTextures);
    s.counts.withheldBytes += imageBytes;
}

void notePassed(Passed why)
{
    State &s = state();
    std::lock_guard lock(s.mutex);
    (void)why;
    ++s.counts.passedNotProduced;
}

void noteSplit()
{
    State &s = state();
    std::lock_guard lock(s.mutex);
    ++s.counts.split;
}

void noteContinuedInPacket()
{
    State &s = state();
    std::lock_guard lock(s.mutex);
    ++s.counts.continuedInPacket;
}

namespace
{
// A 4x4 of row vectors from VU1 data memory, quads `first` to `first + 3`.
void quadsMatrix(const uint8_t *vu1, uint32_t first, float out[16])
{
    std::memcpy(out, vu1 + first * 16u, 16u * sizeof(float));
}

void multiply(const float a[16], const float b[16], float out[16])
{
    float r[16];
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            r[i * 4 + j] = a[i * 4 + 0] * b[0 * 4 + j] + a[i * 4 + 1] * b[1 * 4 + j] + a[i * 4 + 2] * b[2 * 4 + j] +
                           a[i * 4 + 3] * b[3 * 4 + j];
    std::memcpy(out, r, sizeof(r));
}

// Gauss-Jordan with partial pivoting; false when `m` is singular.
bool invert(const float m[16], float out[16])
{
    double a[4][8];
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 8; ++j)
            a[i][j] = j < 4 ? m[i * 4 + j] : (j - 4 == i ? 1.0 : 0.0);
    for (int c = 0; c < 4; ++c)
    {
        int pivot = c;
        for (int r = c + 1; r < 4; ++r)
            if (std::fabs(a[r][c]) > std::fabs(a[pivot][c]))
                pivot = r;
        if (std::fabs(a[pivot][c]) < 1e-12)
            return false;
        if (pivot != c)
            for (int j = 0; j < 8; ++j)
                std::swap(a[c][j], a[pivot][j]);
        const double d = a[c][c];
        for (int j = 0; j < 8; ++j)
            a[c][j] /= d;
        for (int r = 0; r < 4; ++r)
            if (r != c && a[r][c] != 0.0)
            {
                const double f = a[r][c];
                for (int j = 0; j < 8; ++j)
                    a[r][j] -= f * a[c][j];
            }
    }
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            out[i * 4 + j] = static_cast<float>(a[i][j + 4]);
    return true;
}

// `m` followed by the window's offset: x - ofx and y - ofy after the divide.
void foldOffset(float m[16], float ofx, float ofy)
{
    for (int i = 0; i < 4; ++i)
    {
        m[i * 4 + 0] -= m[i * 4 + 3] * ofx;
        m[i * 4 + 1] -= m[i * 4 + 3] * ofy;
    }
}

// Whether model x view x projection x viewport is the program's own matrix
// (68-71), column by column within 2e-3 of the column's largest entry.
bool sameMatrix(const float a[16], const float (&b)[4][4])
{
    for (int j = 0; j < 4; ++j)
    {
        float scale = 0.0f, error = 0.0f;
        for (int i = 0; i < 4; ++i)
        {
            scale = std::max(scale, std::fabs(b[i][j]));
            error = std::max(error, std::fabs(a[i * 4 + j] - b[i][j]));
        }
        if (!(error <= 2e-3f * scale + 1e-6f))
            return false;
    }
    return true;
}

native::Compare alphaCompare(uint32_t atst)
{
    static constexpr native::Compare table[8] = {
        native::Compare::Never,        native::Compare::Always,  native::Compare::Less,
        native::Compare::LessEqual,    native::Compare::Equal,   native::Compare::GreaterEqual,
        native::Compare::Greater,      native::Compare::NotEqual};
    return table[atst & 7u];
}

bool indexedPsm(uint32_t psm)
{
    return psm == kT8 || psm == kT4 || psm == 0x1Bu || psm == 0x24u || psm == 0x2Cu;
}

// The blend ALPHA means, (A - B) * C + D; A, B, D: 0 Cs, 1 Cd, 2 zero; C:
// 0 As, 1 Ad, 2 FIX. Every such equation is Cs * Fs + Cd * Fd, each factor
// 0, 1, C, 1 - C or -C: a GPU blend, a negative factor its op's subtract.
// False for C 3 (reserved) and a factor of 1 + C (A and D both Cs or Cd),
// which a GPU blend has no factor for.
bool blendOf(uint64_t alpha, native::Material &m)
{
    const uint32_t a = alpha & 3u, b = (alpha >> 2) & 3u, c = (alpha >> 4) & 3u, d = (alpha >> 6) & 3u;
    m.blending = true;
    m.blendFactor = static_cast<uint8_t>((alpha >> 32) & 0xFFu);
    // The coefficient of a color (0 Cs, 1 Cd): k1 * C + k0.
    const auto coefficient = [&](uint32_t color, int &k1, int &k0) {
        k1 = (a == color ? 1 : 0) - (b == color ? 1 : 0);
        k0 = d == color ? 1 : 0;
    };
    const native::BlendFactor withC = c == 0u ? native::BlendFactor::SrcAlpha
                                      : c == 1u ? native::BlendFactor::DstAlpha
                                                : native::BlendFactor::Fixed;
    const native::BlendFactor withoutC = c == 0u ? native::BlendFactor::InvSrcAlpha
                                         : c == 1u ? native::BlendFactor::InvDstAlpha
                                                   : native::BlendFactor::InvFixed;
    bool known = c != 3u;
    bool negative[2] = {};
    native::BlendFactor factors[2];
    for (uint32_t color = 0; color < 2u; ++color)
    {
        int k1, k0;
        coefficient(color, k1, k0);
        native::BlendFactor &f = factors[color];
        if (k1 == 0)
            f = k0 ? native::BlendFactor::One : native::BlendFactor::Zero;
        else if (k1 == 1 && k0 == 0)
            f = withC;
        else if (k1 == -1 && k0 == 1)
            f = withoutC;
        else if (k1 == -1 && k0 == 0)
        {
            f = withC;
            negative[color] = true;
        }
        else
        {
            f = native::BlendFactor::One; // 1 + C
            known = false;
        }
    }
    m.srcFactor = factors[0];
    m.dstFactor = factors[1];
    m.blendOp = negative[0] ? native::BlendOp::ReverseSubtract
                : negative[1] ? native::BlendOp::Subtract
                              : native::BlendOp::Add;
    return known;
}

// The alpha, destination alpha and depth tests TEST means, with ZBUF's mask.
bool testOf(uint64_t test, bool zmask, native::Material &m)
{
    if (test & 1u)
    {
        m.alphaTest = alphaCompare(static_cast<uint32_t>(test >> 1));
        m.alphaRef = static_cast<uint8_t>((test >> 4) & 0xFFu);
        static constexpr native::AlphaFail fails[4] = {native::AlphaFail::Nothing, native::AlphaFail::ColorOnly,
                                                      native::AlphaFail::DepthOnly, native::AlphaFail::RgbOnly};
        m.alphaFail = fails[(test >> 12) & 3u];
    }
    const bool zte = ((test >> 16) & 1u) != 0u;
    static constexpr native::Compare depths[4] = {native::Compare::Never, native::Compare::Always,
                                                  native::Compare::GreaterEqual, native::Compare::Greater};
    m.depthTest = zte ? depths[(test >> 17) & 3u] : native::Compare::Always;
    m.depthWrite = !zmask && m.depthTest != native::Compare::Never;
    // DATE, by DATM: the pixels whose alpha bit 7 is DATM's.
    m.destinationAlphaTest = ((test >> 14) & 1u) ? static_cast<int8_t>((test >> 15) & 1u) : int8_t(-1);
    return true;
}

// Locked. The material the draw state means; false where some part of it
// has no exact meaning here (counted by reason).
} // namespace
bool sourceOf(State &s, const GSTex0Reg &t, native::Material &m);
namespace
{
bool materialOf(State &s, const GSDrawState &state, native::Material &m)
{
    const GSContext &c = state.context;
    bool known = true;
    if (state.prim.tme)
    {
        const GSTex0Reg &t = c.tex0;
        // As a 2D piece's: a target drawn there, a produced texture, or a
        // host upload's image, whichever was written last (sourceOf).
        if (!sourceOf(s, t, m))
        {
            ++s.counts.textureMiss;
            const auto at = s.residentTexture.find(t.tbp0);
            if (at != s.residentTexture.end() && at->second.first != (t.psm & 0x3Fu))
            {
                ++s.counts.textureMissPsm;
                static uint64_t seen[64] = {};
                const uint32_t pair = at->second.first & 0x3Fu;
                if (std::getenv("RG_NATIVE_MESH_DUMP") && !(seen[pair] & (1ull << (t.psm & 0x3Fu))))
                {
                    seen[pair] |= 1ull << (t.psm & 0x3Fu);
                    std::fprintf(stderr, "[mesh-miss] tbp %x recorded psm %x, sampled psm %x tw %u th %u\n", t.tbp0,
                                 pair, t.psm, t.tw, t.th);
                }
            }
            else if (indexedPsm(t.psm) && at != s.residentTexture.end())
                ++s.counts.paletteMiss;
            known = false;
        }
        else if ((t.psm & 0x3Fu) == 0x01u)
        {
            // CT24, a target or a CT32 texture: alpha from TEXA (as piece()).
            m.fixedTextureAlpha = state.texa.ta0;
            m.alphaZeroOnBlack = state.texa.aem;
        }
        else if (m.sourceTarget && (t.psm & 0x3Fu) != 0x00u)
            known = false; // a target read in another format: not modelled
        m.textureWidth = static_cast<uint16_t>(1u << std::min<uint32_t>(t.tw, 10u));
        m.textureHeight = static_cast<uint16_t>(1u << std::min<uint32_t>(t.th, 10u));
        m.linear = state.linearFilter;
        const uint32_t wms = static_cast<uint32_t>(c.clamp & 3u), wmt = static_cast<uint32_t>((c.clamp >> 2) & 3u);
        m.clampU = wms != 0u;
        m.clampV = wmt != 0u;
        // Region clamp and repeat (a tile of a sheet): the renderer's.
        m.wrapU = static_cast<uint8_t>(wms);
        m.wrapV = static_cast<uint8_t>(wmt);
        m.regionU[0] = static_cast<uint16_t>((c.clamp >> 4) & 0x3FFu);
        m.regionU[1] = static_cast<uint16_t>((c.clamp >> 14) & 0x3FFu);
        m.regionV[0] = static_cast<uint16_t>((c.clamp >> 24) & 0x3FFu);
        m.regionV[1] = static_cast<uint16_t>((c.clamp >> 34) & 0x3FFu);
        if ((wms > 1u || wmt > 1u) && m.sourceTarget)
        {
            ++s.counts.unknownClamp; // a target's region: not fetched so
            known = false;
        }
        static constexpr native::TextureFunction functions[4] = {
            native::TextureFunction::Modulate, native::TextureFunction::Decal, native::TextureFunction::Highlight,
            native::TextureFunction::Highlight2};
        m.function = functions[t.tfx & 3u];
        m.textureAlpha = t.tcc != 0u;
    }

    if (state.prim.abe && !blendOf(c.alpha, m))
    {
        ++s.counts.unknownBlend;
        known = false;
    }

    if (!testOf(c.test, c.zbuf.zmask, m))
    {
        ++s.counts.unknownOther;
        known = false;
    }
    m.fba = (c.fba & 1u) != 0u;

    // FBMSK: a channel is written when none of its bits are masked.
    const uint32_t mask = c.frame.fbmsk;
    m.colorWrite = 0u;
    bool partial = false;
    for (uint32_t ch = 0; ch < 4u; ++ch)
    {
        const uint32_t bits = (mask >> (ch * 8u)) & 0xFFu;
        if (bits == 0u)
            m.colorWrite |= static_cast<uint8_t>(1u << ch);
        else if (bits != 0xFFu)
            partial = true;
    }
    if (partial)
    {
        ++s.counts.unknownWriteMask;
        known = false;
    }
    m.fog = state.prim.fge;
    m.cullBack = false; // the producer's indices already leave out what the program culls
    return known;
}

// Locked. The id of the depth buffer at `base`, declared like the color
// target it is drawn with.
native::Id depthTarget(State &s, uint32_t base, uint32_t colorBase, native::Id color)
{
    const auto at = s.depthAt.find(base);
    if (at != s.depthAt.end())
        return at->second;
    native::Target record;
    record.id = s.nextTarget++;
    record.role = color == kSceneTarget ? native::TargetRole::SceneDepth : native::TargetRole::Offscreen;
    record.format = native::PixelFormat::Depth32;
    record.width = 640u;
    record.height = 448u;
    if (const auto declared = s.targets.find(colorBase); declared != s.targets.end())
    {
        record.width = declared->second.width;
        record.height = declared->second.height;
    }
    s.depthAt.emplace(base, record.id);
    s.depthRecords[record.id] = record;
    ++s.counts.targetsNew;
    native::push(native::Target(record));
    return record.id;
}

// Locked. The camera's id, a record sent when it is new.
native::Id cameraOf(State &s, const float view[16], const float projection[16], const float viewport[16])
{
    uint64_t hash = 1469598103934665603ull;
    const auto mix = [&](const float *m) {
        for (int i = 0; i < 16; ++i)
        {
            uint32_t bits;
            std::memcpy(&bits, &m[i], 4u);
            hash = (hash ^ bits) * 1099511628211ull;
        }
    };
    mix(view);
    mix(projection);
    mix(viewport);
    const auto at = s.cameraIds.find(hash);
    if (at != s.cameraIds.end())
        return at->second;
    if (s.cameraIds.size() >= native::kCameraWindow) // the renderer keeps no more (native_records.h)
        s.cameraIds.clear();
    native::Camera record;
    record.id = s.nextCamera++;
    std::memcpy(record.view, view, sizeof(record.view));
    std::memcpy(record.projection, projection, sizeof(record.projection));
    std::memcpy(record.viewport, viewport, sizeof(record.viewport));
    s.cameraIds.emplace(hash, record.id);
    ++s.counts.camerasNew;
    native::push(native::Camera(record));
    return record.id;
}
} // namespace

bool mesh(const GSNativeMesh &mesh, const GSDrawState *drawState, const uint8_t *vu1Data, uint32_t source)
{
    if (!native::enabled() || !vu1Data)
        return false;
    // A chunk the program clips (h.clips: its slot E clips at z = -w and
    // z = w) keeps the triangles crossing the guard band: the GS backend
    // draws them clipped by the planes, and here the GPU clips them in clip
    // space. Skipping them left holes in floors near the camera.
    // RG_NATIVE_GUARD_CLIPPED=1 skips them as before (for comparing).
    static const bool guardClipped = [] {
        const char *v = std::getenv("RG_NATIVE_GUARD_CLIPPED");
        return v && std::strcmp(v, "0") != 0;
    }();
    GSNativeMesh::Header h = mesh.header;
    if (h.clips && !guardClipped)
        h.guardBand = 0u;
    const uint32_t count = static_cast<uint32_t>(mesh.vertices.size());

    native::MeshDraw draw;
    draw.source = source;
    // The program scales its window depth and caps it (VU quad 87.z, quad
    // 1.y): decals at 1.01 and 1.02 sit in front of their surfaces.
    draw.depthScale = mesh.header.depthScale;
    draw.clips = mesh.header.clips;
    draw.depthMax = mesh.header.depthMax;

    // The triangles the program draws: a strip's every vertex from the
    // third on, a list's every third, less those the program culls (the
    // GS front end's rule for this mesh, gsNativeMeshSkips).
    const bool culls = h.guardBand || h.backface;
    thread_local std::vector<GSNativeMeshPoint> points;
    if (culls)
    {
        // Only what the skip rule reads (px, py, outside), by the same
        // operations as gsNativeMeshPoint, so the same bits.
        points.resize(count);
        const float m00 = h.matrix[0][0], m01 = h.matrix[0][1], m02 = h.matrix[0][2], m03 = h.matrix[0][3];
        const float m10 = h.matrix[1][0], m11 = h.matrix[1][1], m12 = h.matrix[1][2], m13 = h.matrix[1][3];
        const float m20 = h.matrix[2][0], m21 = h.matrix[2][1], m22 = h.matrix[2][2], m23 = h.matrix[2][3];
        const float m30 = h.matrix[3][0], m31 = h.matrix[3][1], m32 = h.matrix[3][2], m33 = h.matrix[3][3];
        const bool guardBand = h.guardBand != 0u;
        const float bs0 = h.bandScale[0], bs1 = h.bandScale[1], bs2 = h.bandScale[2];
        const float bo0 = h.bandOffset[0] * bs0, bo1 = h.bandOffset[1] * bs1, bo2 = h.bandOffset[2] * bs2;
        const GSNativeMesh::Vertex *verts = mesh.vertices.data();
        GSNativeMeshPoint *pts = points.data();
        uint32_t k = 0;
#if defined(__AVX2__)
        {
            const __m256 vm00 = _mm256_set1_ps(m00), vm01 = _mm256_set1_ps(m01), vm02 = _mm256_set1_ps(m02),
                         vm03 = _mm256_set1_ps(m03);
            const __m256 vm10 = _mm256_set1_ps(m10), vm11 = _mm256_set1_ps(m11), vm12 = _mm256_set1_ps(m12),
                         vm13 = _mm256_set1_ps(m13);
            const __m256 vm20 = _mm256_set1_ps(m20), vm21 = _mm256_set1_ps(m21), vm22 = _mm256_set1_ps(m22),
                         vm23 = _mm256_set1_ps(m23);
            const __m256 vm30 = _mm256_set1_ps(m30), vm31 = _mm256_set1_ps(m31), vm32 = _mm256_set1_ps(m32),
                         vm33 = _mm256_set1_ps(m33);
            const __m256 vbs0 = _mm256_set1_ps(bs0), vbs1 = _mm256_set1_ps(bs1), vbs2 = _mm256_set1_ps(bs2);
            const __m256 vbo0 = _mm256_set1_ps(bo0), vbo1 = _mm256_set1_ps(bo1), vbo2 = _mm256_set1_ps(bo2);
            const __m256 vZero = _mm256_setzero_ps();
            const __m256 vOne = _mm256_set1_ps(1.0f);
            const __m256 vNegOne = _mm256_set1_ps(-1.0f);
            const __m256 vSignMask = _mm256_set1_ps(-0.0f);
            const __m256 vFltMax = _mm256_set1_ps(std::numeric_limits<float>::max());
            for (; k + 8u <= count; k += 8u)
            {
                const __m256 vx = _mm256_set_ps(verts[k + 7].x, verts[k + 6].x, verts[k + 5].x, verts[k + 4].x,
                                                verts[k + 3].x, verts[k + 2].x, verts[k + 1].x, verts[k + 0].x);
                const __m256 vy = _mm256_set_ps(verts[k + 7].y, verts[k + 6].y, verts[k + 5].y, verts[k + 4].y,
                                                verts[k + 3].y, verts[k + 2].y, verts[k + 1].y, verts[k + 0].y);
                const __m256 vz = _mm256_set_ps(verts[k + 7].z, verts[k + 6].z, verts[k + 5].z, verts[k + 4].z,
                                                verts[k + 3].z, verts[k + 2].z, verts[k + 1].z, verts[k + 0].z);
                // Separate mul + add (no FMA) to match VU1 rounding to the bit.
                const __m256 c0 = _mm256_add_ps(_mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(vx, vm00), _mm256_mul_ps(vy, vm10)), _mm256_mul_ps(vz, vm20)), vm30);
                const __m256 c1 = _mm256_add_ps(_mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(vx, vm01), _mm256_mul_ps(vy, vm11)), _mm256_mul_ps(vz, vm21)), vm31);
                const __m256 c2 = _mm256_add_ps(_mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(vx, vm02), _mm256_mul_ps(vy, vm12)), _mm256_mul_ps(vz, vm22)), vm32);
                const __m256 c3 = _mm256_add_ps(_mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(vx, vm03), _mm256_mul_ps(vy, vm13)), _mm256_mul_ps(vz, vm23)), vm33);
                const __m256 isZero = _mm256_cmp_ps(c3, vZero, _CMP_EQ_OQ);
                const __m256 signMax = _mm256_or_ps(_mm256_and_ps(c3, vSignMask), vFltMax);
                const __m256 vq = _mm256_blendv_ps(_mm256_div_ps(vOne, c3), signMax, isZero);
                const __m256 vpx = _mm256_mul_ps(c0, vq);
                const __m256 vpy = _mm256_mul_ps(c1, vq);
                alignas(32) float qArr[8], pxArr[8], pyArr[8];
                _mm256_store_ps(qArr, vq);
                _mm256_store_ps(pxArr, vpx);
                _mm256_store_ps(pyArr, vpy);
                int outMask = 0;
                if (guardBand)
                {
                    const __m256 g0 = _mm256_add_ps(_mm256_mul_ps(vpx, vbs0), vbo0);
                    const __m256 g1 = _mm256_add_ps(_mm256_mul_ps(vpy, vbs1), vbo1);
                    const __m256 g2 = _mm256_add_ps(_mm256_mul_ps(_mm256_mul_ps(c2, vq), vbs2), vbo2);
                    const __m256 o0 = _mm256_or_ps(_mm256_cmp_ps(g0, vOne, _CMP_GT_OQ), _mm256_cmp_ps(g0, vNegOne, _CMP_LT_OQ));
                    const __m256 o1 = _mm256_or_ps(_mm256_cmp_ps(g1, vOne, _CMP_GT_OQ), _mm256_cmp_ps(g1, vNegOne, _CMP_LT_OQ));
                    const __m256 o2 = _mm256_or_ps(_mm256_cmp_ps(g2, vOne, _CMP_GT_OQ), _mm256_cmp_ps(g2, vNegOne, _CMP_LT_OQ));
                    outMask = _mm256_movemask_ps(_mm256_or_ps(_mm256_or_ps(o0, o1), o2));
                }
                for (uint32_t j = 0; j < 8u; ++j)
                {
                    GSNativeMeshPoint &p = pts[k + j];
                    p.q = qArr[j];
                    p.px = pxArr[j];
                    p.py = pyArr[j];
                    p.outside = ((outMask >> j) & 1) != 0;
                }
            }
        }
#endif
        for (; k < count; ++k)
        {
#if defined(__clang__)
#pragma clang fp contract(off) // rounded as the VU1's separate multiply and add
#endif
            const GSNativeMesh::Vertex &v = verts[k];
            const float c0 = v.x * m00 + v.y * m10 + v.z * m20 + m30;
            const float c1 = v.x * m01 + v.y * m11 + v.z * m21 + m31;
            const float c2 = v.x * m02 + v.y * m12 + v.z * m22 + m32;
            const float c3 = v.x * m03 + v.y * m13 + v.z * m23 + m33;
            GSNativeMeshPoint &p = pts[k];
            const float q = gsNativeReciprocal(c3);
            p.q = q;
            p.px = c0 * q;
            p.py = c1 * q;
            if (guardBand)
            {
                const float g0 = p.px * bs0 + bo0;
                const float g1 = p.py * bs1 + bo1;
                const float g2 = (c2 * q) * bs2 + bo2;
                p.outside = (g0 > 1.0f || g0 < -1.0f) || (g1 > 1.0f || g1 < -1.0f) || (g2 > 1.0f || g2 < -1.0f);
            }
            else
            {
                p.outside = false;
            }
        }
    }
    const bool lists = h.triangleList != 0u;
    const bool listCull = lists && h.backface;
    uint64_t skipped = 0u;
    thread_local std::vector<uint32_t> tmpIndices;
    if (!culls)
    {
        if (count < 3u)
        {
            tmpIndices.clear();
        }
        else if (lists)
        {
            const uint32_t idxCount = (count / 3u) * 3u;
            tmpIndices.resize(idxCount);
            uint32_t *dst = tmpIndices.data();
            for (uint32_t k = 0u; k < idxCount; ++k)
                dst[k] = k;
        }
        else
        {
            const uint32_t idxCount = (count - 2u) * 3u;
            tmpIndices.resize(idxCount);
            uint32_t *dst = tmpIndices.data();
            for (uint32_t k = 2u; k < count; ++k)
            {
                *dst++ = k - 2u;
                *dst++ = k - 1u;
                *dst++ = k;
            }
        }
    }
    else
    {
        float winding = listCull ? -h.winding : h.winding;
        const uint32_t maxIndices = count >= 2u ? (count - 2u) * 3u : 0u;
        tmpIndices.resize(maxIndices);
        uint32_t *dst = tmpIndices.data();
        const GSNativeMeshPoint *pts = points.data();
        const bool clipBackface = h.clips && h.backface;
        for (uint32_t k = 1; k < count; ++k)
        {
            const bool judged = !listCull || k % 3u == 2u;
            bool skip = judged && gsNativeMeshSkips(h, pts, k, winding);
            if (clipBackface && judged && k >= 2u)
            {
                const float wSign = pts[k - 2u].q * pts[k - 1u].q * pts[k].q;
                if (wSign < 0.0f)
                {
                    GSNativeMesh::Header facingOnly = h;
                    facingOnly.guardBand = 0u;
                    skip = gsNativeMeshSkips(facingOnly, pts, k, -winding);
                }
            }
            if (!listCull)
                winding = -winding;
            const bool drawn = k >= 2u && (lists ? k % 3u == 2u : true);
            if (!drawn)
                continue;
            if (skip)
            {
                ++skipped;
                continue;
            }
            *dst++ = k - 2u;
            *dst++ = k - 1u;
            *dst++ = k;
        }
        tmpIndices.resize(static_cast<size_t>(dst - tmpIndices.data()));
    }

    if (tmpIndices.empty())
    {
        State &s = state();
        std::lock_guard lock(s.mutex);
        ++s.counts.meshes;
        s.counts.trianglesSkipped += skipped;
        return drawState != nullptr;
    }

    thread_local std::vector<native::Vertex> tmpVertices;
    tmpVertices.resize(count);
    for (uint32_t k = 0; k < count; ++k)
    {
        const GSNativeMesh::Vertex &in = mesh.vertices[k];
        native::Vertex &out = tmpVertices[k];
        out.position[0] = in.x;
        out.position[1] = in.y;
        out.position[2] = in.z;
        out.uv[0] = in.u;
        out.uv[1] = in.v;
        out.color[0] = std::fmin(in.r, h.colorMax[0]);
        out.color[1] = std::fmin(in.g, h.colorMax[1]);
        out.color[2] = std::fmin(in.b, h.colorMax[2]);
        out.color[3] = std::fmin(in.a, h.colorMax[3]);
        out.fog = 255.0f;
    }
    std::memcpy(draw.fog, h.fog, sizeof(draw.fog));

    // The camera and the model, as the game keeps them in VU1 data memory.
    float model[16], view[16], projection[16], viewport[16], whole[16];
    quadsMatrix(vu1Data, 60u, model);
    quadsMatrix(vu1Data, 24u, view);
    quadsMatrix(vu1Data, 8u, projection);
    quadsMatrix(vu1Data, 4u, viewport);
    // Quads 4-7 are the projection all the way to the window (8-11 times
    // the screen's scale and offset), not a viewport after 8-11: the
    // program's matrix is model x view x (4-7). The camera keeps 8-11 as
    // its clip space and the rest, inverse(8-11) x (4-7), as its viewport.
    // Cache view*toWindow and inverse(projection)*toWindow across meshes
    // sharing the same camera (almost every chunk in a frame).
    struct CamCache
    {
        bool valid = false;
        float view[16] = {};
        float projection[16] = {};
        float toWindow[16] = {};
        float viewToWindow[16] = {};
        bool invOk = false;
        float viewport[16] = {};
    };
    thread_local CamCache t_cam;
    const bool sameViewToWin = t_cam.valid && std::memcmp(t_cam.view, view, sizeof(view)) == 0 &&
                               std::memcmp(t_cam.toWindow, viewport, sizeof(viewport)) == 0;
    const bool sameProjToWin = t_cam.valid && std::memcmp(t_cam.projection, projection, sizeof(projection)) == 0 &&
                               std::memcmp(t_cam.toWindow, viewport, sizeof(viewport)) == 0;
    if (!sameViewToWin)
    {
        multiply(view, viewport, t_cam.viewToWindow);
        std::memcpy(t_cam.view, view, sizeof(view));
    }
    if (!sameProjToWin)
    {
        float inverse[16];
        t_cam.invOk = invert(projection, inverse);
        if (t_cam.invOk)
            multiply(inverse, viewport, t_cam.viewport);
        std::memcpy(t_cam.projection, projection, sizeof(projection));
    }
    if (!sameViewToWin || !sameProjToWin)
    {
        std::memcpy(t_cam.toWindow, viewport, sizeof(viewport));
        t_cam.valid = true;
    }
    multiply(model, t_cam.viewToWindow, whole);
    const bool split = t_cam.invOk && sameMatrix(whole, h.matrix);
    if (split)
        std::memcpy(viewport, t_cam.viewport, sizeof(viewport));

    State &s = state();
    std::lock_guard lock(s.mutex);
    forgetEvicted(s);
    ++s.counts.meshes;
    s.counts.triangles += tmpIndices.size() / 3u;
    s.counts.trianglesSkipped += skipped;
    if (!drawState)
    {
        ++s.counts.meshesNoState;
        return false;
    }
    const GSContext &c = drawState->context;
    const float ofx = static_cast<float>(c.xyoffset.ofx) / 16.0f;
    const float ofy = static_cast<float>(c.xyoffset.ofy) / 16.0f;
    if (split)
    {
        foldOffset(viewport, ofx, ofy);
        draw.camera = cameraOf(s, view, projection, viewport);
        s.lastCamera = draw.camera;
        const uint64_t flip = rg::graphics::guestFlips();
        if (flip != s.depthScaleFlip || std::fabs(viewport[10]) >= std::fabs(s.lastDepthScale))
        {
            s.depthScaleFlip = flip;
            s.lastDepthScale = viewport[10];
            s.lastDepthOffset = viewport[14];
        }
        draw.hasModel = true;
        std::memcpy(draw.model, model, sizeof(draw.model));
        draw.floatDepth = true;
        ++s.counts.meshesSplit;
    }
    else
    {
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j)
                draw.model[i * 4 + j] = h.matrix[i][j];
        foldOffset(draw.model, ofx, ofy);
        draw.hasModel = true;
        // Object to the target's pixels: the renderer needs no camera for
        // it, only the newest one's depth mapping (it was dropped without
        // one, so a gate whose matrix did not split blinked).
        draw.windowModel = true;
        draw.camera = s.lastCamera;
        ++s.counts.meshesWhole;
    }

    bool known = materialOf(s, *drawState, draw.material);
    const uint32_t frameBase = c.frame.fbp * 32u;
    uint32_t seqKey = frameBase; // the buffer's, or its narrow view's
    if (narrow(s, frameBase, c.frame.fbw))
    {
        seqKey = viewKey(frameBase, c.frame.fbw);
        draw.target = viewTarget(s, frameBase, c.frame.fbw, c.scissor.x1 + 1u, c.scissor.y1 + 1u);
        draw.material.depthTest = native::Compare::Always; // a view has no depth of its own
        draw.material.depthWrite = false;
        ++s.counts.viewWrites;
    }
    else
        draw.target = s.targetAt.count(frameBase)
                          ? targetFor(s, frameBase, c.scissor.x1 + 1u, c.scissor.y1 + 1u, c.frame.psm)
                          : 0u;
    if (draw.target == 0u)
    {
        // A buffer the game never named: the renderer has nowhere to draw
        // it, so the GS keeps it (review of #41).
        ++s.counts.targetMiss;
        return false;
    }
    if (draw.material.depthTest != native::Compare::Always || draw.material.depthWrite)
        draw.depthTarget = depthTarget(s, c.zbuf.zbp * 32u, frameBase, draw.target);
    draw.scissor = {c.scissor.x0, c.scissor.y0, c.scissor.x1 + 1, c.scissor.y1 + 1};
    draw.fogColor[0] = drawState->fogR;
    draw.fogColor[1] = drawState->fogG;
    draw.fogColor[2] = drawState->fogB;
    draw.material.known = known;
    if (known)
        ++s.counts.materialKnown;
    if (draw.target != s.layer || s.layer == 0u) // a routed draw leaves the buffer as it was
        s.drawnSeq[seqKey] = ++s.sequence;
    if (const uint64_t dumpFlip = triggeredDumpFlip(); dumpFlip != 0u && rg::graphics::guestFlips() == dumpFlip)
    {
        const GSContext &c = drawState->context;
        const native::Material &m = draw.material;
        uint32_t declaredW = 0u, declaredH = 0u;
        if (m.sourceTarget)
            for (const auto &[base, t] : s.targets)
                if (t.id == m.sourceTarget)
                {
                    declaredW = t.width;
                    declaredH = t.height;
                }
        std::fprintf(stderr,
                     "[mesh-dump] source declared %ux%u | fbp %04x -> target %u depth %u cam %u | tme %d tbp %05x tbw %u psm %02x %ux%u cbp "
                     "%05x csa %u tfx %u tcc %u -> %s %u palette %u | alpha %llx test %llx clamp %llx | %zu vertices%s\n",
                     declaredW, declaredH, c.frame.fbp * 32u, draw.target, draw.depthTarget, draw.camera,
                     int(drawState->prim.tme),
                     c.tex0.tbp0, c.tex0.tbw, c.tex0.psm & 0x3Fu, 1u << c.tex0.tw, 1u << c.tex0.th, c.tex0.cbp,
                     c.tex0.csa, c.tex0.tfx, c.tex0.tcc, m.sourceTarget ? "target" : "texture",
                     m.sourceTarget ? m.sourceTarget : m.texture, m.palette, (unsigned long long)c.alpha,
                     (unsigned long long)c.test, (unsigned long long)c.clamp, tmpVertices.size(),
                     m.known ? "" : " (unknown)");
    }
    native::pushMesh(std::move(draw), tmpVertices.data(), static_cast<uint32_t>(tmpVertices.size()),
                     tmpIndices.data(), static_cast<uint32_t>(tmpIndices.size()));
    return true;
}

namespace
{
// Bits a host upload sends a pixel of, by DPSM; 0: not one kept.
uint32_t hostBits(uint32_t psm)
{
    switch (psm)
    {
    case kCT32: return 32u;
    case kCT16: case kCT16S: return 16u;
    case kT8: case 0x1Bu: return 8u;               // T8, T8H
    case kT4: case 0x24u: case 0x2Cu: return 4u;   // T4, T4HL, T4HH
    default: return 0u;
    }
}

// The bits of each 32-bit word a format in a 32-bit word holds; the others
// (CT16, T8, T4) lay memory out their own way: all of it.
uint32_t wordBits(uint32_t psm)
{
    switch (psm)
    {
    case kCT32: return 0xFFFFFFFFu;
    case 0x1Bu: return 0xFF000000u;
    case 0x24u: return 0x0F000000u;
    case 0x2Cu: return 0xF0000000u;
    default: return 0u;
    }
}

// The bytes of GS memory an image covers, roughly (rows of whole pages
// aside), from its base.
uint64_t hostSpan(uint32_t psm, uint32_t dbw, uint32_t height)
{
    const uint64_t texels = uint64_t(dbw) * 64u * height;
    if (wordBits(psm))
        return texels * 4u;
    return texels * hostBits(psm) / 8u;
}

// Locked. The host image a texturing read names: its format, at its base,
// at the buffer width it was written with (a palette's: any). Null when
// none.
State::HostImage *hostImageFor(State &s, uint32_t base, uint32_t psm, uint32_t bufferWidth, bool anyWidth = false)
{
    if (s.hostImages.empty())
        return nullptr;
    const auto at = s.hostImages.find({base, psm});
    if (at == s.hostImages.end())
        return nullptr;
    if (!anyWidth && at->second.dbw != std::max(bufferWidth, 1u))
    {
        ++s.counts.hostReadsRefused;
        return nullptr;
    }
    return &at->second;
}

// Locked. A record of a host image as a texture of the read's size (texels
// past what was written are 0): the one made before while unchanged.
native::Id hostTexture(State &s, const State::HostImage &image, const GSTex0Reg &t)
{
    const uint32_t psm = t.psm & 0x3Fu;
    const uint32_t width = 1u << std::min<uint32_t>(t.tw, 10u), height = 1u << std::min<uint32_t>(t.th, 10u);
    const uint64_t read = (uint64_t(t.tbp0) << 24) | (uint64_t(psm) << 8) | (uint64_t(t.tw & 15u) << 4) | (t.th & 15u);
    State::HostRecord &made = s.hostTextures[read];
    if (made.id != 0u && made.version == image.version && s.textureKeys.count(made.id))
        return made.id;
    const uint32_t stride = image.dbw * 64u;
    const uint32_t bytesPer = psm == kCT32 ? 4u : (psm == kCT16 || psm == kCT16S) ? 2u : 1u;
    const bool rgba = bytesPer > 1u;
    auto out = std::make_shared<std::vector<uint8_t>>(size_t(width) * height * (rgba ? 4u : 1u), uint8_t(0));
    for (uint32_t y = 0; y < height && y < image.height; ++y)
    {
        const uint8_t *row = image.pixels.data() + size_t(y) * stride * bytesPer;
        uint8_t *dst = out->data() + size_t(y) * width * (rgba ? 4u : 1u);
        const uint32_t n = std::min(width, stride);
        if (bytesPer == 2u)
            for (uint32_t x = 0; x < n; ++x)
                ct16(uint16_t(row[x * 2u] | (row[x * 2u + 1u] << 8)), dst + x * 4u);
        else
            std::memcpy(dst, row, size_t(n) * bytesPer);
    }
    const uint64_t hash = imageHash(out->data(), out->size());
    s.counts.bytesHashed += out->size();
    made.version = image.version;
    const uint64_t key = keyOf(hash, psm | 0x200u, width, height);
    if (const auto known = s.textureIds.find(key); known != s.textureIds.end())
    {
        ++s.counts.hostTexturesKnown;
        made.id = known->second;
        return made.id;
    }
    native::Texture record;
    record.width = static_cast<uint16_t>(width);
    record.height = static_cast<uint16_t>(height);
    record.format = rgba ? native::PixelFormat::Rgba8 : native::PixelFormat::Index8;
    record.id = s.nextTexture++;
    if (dumpingTextures())
        s.keptTextures[record.id] = {out, record.width, record.height,
                                     record.format == native::PixelFormat::Index8};
    s.texels[record.id] = {out, record.width, record.height, record.format == native::PixelFormat::Index8};
    record.texels = std::move(out);
    s.textureIds[key] = record.id;
    s.textureKeys[record.id] = key;
    made.id = record.id;
    ++s.counts.hostTexturesNew;
    native::push(std::move(record));
    return made.id;
}

// Locked. A host image read as a palette (CSM1, CSA 0): 16 entries from
// an 8x2 rectangle, 256 from 16x16 (entries 8-15 and 16-23 of each 32
// swapped). 0 when it holds less.
native::Id hostPalette(State &s, const State::HostImage &image, uint32_t cbp, uint32_t entries)
{
    const uint32_t columns = entries == 256u ? 16u : 8u, rows = entries == 256u ? 16u : 2u;
    const uint32_t stride = image.dbw * 64u;
    const bool is16 = image.psm != kCT32;
    if (image.height < rows || stride < columns)
        return 0u;
    const uint64_t read = (uint64_t(cbp) << 24) | (uint64_t(image.psm) << 12) | entries;
    State::HostRecord &made = s.hostPalettes[read];
    if (made.id != 0u && made.version == image.version)
        return made.id;
    auto colors = std::make_shared<std::vector<uint8_t>>(entries * 4u);
    for (uint32_t i = 0; i < entries; ++i)
    {
        const uint32_t at = entries == 256u ? ((i & 0xE7u) | ((i & 0x08u) << 1) | ((i & 0x10u) >> 1)) : i;
        const size_t texel = size_t(at / columns) * stride + at % columns;
        const uint8_t *src = image.pixels.data() + texel * (is16 ? 2u : 4u);
        if (is16)
            ct16(uint16_t(src[0] | (src[1] << 8)), colors->data() + i * 4u);
        else
            std::copy_n(src, 4u, colors->data() + i * 4u);
    }
    const uint64_t hash = imageHash(colors->data(), colors->size());
    made.version = image.version;
    const uint64_t key = keyOf(hash, image.psm | 0x200u, entries, 0u);
    if (const auto known = s.paletteIds.find(key); known != s.paletteIds.end())
    {
        made.id = known->second;
        return made.id;
    }
    native::Palette record;
    record.id = s.nextPalette++;
    record.entries = static_cast<uint16_t>(entries);
    if (dumpingTextures())
        s.keptPalettes[record.id] = {colors, record.entries, 1u, false};
    s.paletteColors[record.id] = colors;
    record.colors = std::move(colors);
    s.paletteIds[key] = record.id;
    made.id = record.id;
    ++s.counts.hostPalettes;
    native::push(std::move(record));
    return made.id;
}

} // namespace

// Locked. The source a texturing draw state names: a target (whose base
// TBP0 is), a texture the VIF1 thread last sent there (and its palette), or
// what a host upload nobody took left there (step 6). False when none.
bool sourceOf(State &s, const GSTex0Reg &t, native::Material &m)
{
    const uint32_t psm = t.psm & 0x3Fu;
    // The game uploads textures into the same memory some of its buffers
    // use (02a00, 02a40): whichever wrote there last, in the stream's
    // order, is what the GS would read.
    const auto tex = s.residentTexture.find(t.tbp0);
    // A CT24 read of a CT32 texture is the same texels, its alpha TEXA's
    // (the caller's): an effect's 64x64 upload read so.
    bool texture = tex != s.residentTexture.end() &&
                   (tex->second.first == psm || (psm == 0x01u && tex->second.first == kCT32));
    State::HostImage *host = hostImageFor(s, t.tbp0, psm, t.tbw);
    if (host && texture)
    {
        const auto taken = s.takenSeq.find(t.tbp0);
        if (taken != s.takenSeq.end() && taken->second > host->seq)
            host = nullptr;
        else
            texture = false;
    }
    // A narrow read of a buffer with narrow views: the view of its width,
    // else whichever of the views and the buffer was drawn last.
    if (!s.viewWidths.empty())
    if (const auto widths = s.viewWidths.find(t.tbp0); widths != s.viewWidths.end() && narrow(s, t.tbp0, t.tbw))
    {
        const auto seqOf = [&](uint32_t key) {
            const auto q = s.drawnSeq.find(key);
            return q == s.drawnSeq.end() ? uint64_t(0) : q->second;
        };
        native::Id id = 0u;
        uint64_t seq = 0u;
        for (const uint32_t w : widths->second)
        {
            const uint32_t key = viewKey(t.tbp0, w);
            const uint64_t q = seqOf(key);
            const auto v = s.views.find(key);
            if (v == s.views.end())
                continue;
            if (w == std::max<uint32_t>(t.tbw, 1u))
            {
                id = v->second.id;
                seq = q;
                break;
            }
            if (q > seq)
            {
                id = v->second.id;
                seq = q;
            }
        }
        const auto uploaded = s.uploadedSeq.find(t.tbp0);
        const bool uploadedLast = uploaded != s.uploadedSeq.end() && uploaded->second > seq;
        const auto own = s.views.find(viewKey(t.tbp0, t.tbw));
        const bool ownWidth = own != s.views.end() && own->second.id == id;
        if (id != 0u && (seq >= seqOf(t.tbp0) || ownWidth) &&
            !((texture || host) && uploadedLast))
        {
            m.sourceTarget = id;
            ++s.counts.viewReads;
            return true;
        }
    }
    const auto at = s.targetAt.find(t.tbp0);
    if (at != s.targetAt.end())
    {
        const auto drawn = s.drawnSeq.find(t.tbp0), uploaded = s.uploadedSeq.find(t.tbp0);
        const bool uploadedLast = uploaded != s.uploadedSeq.end() &&
                                  (drawn == s.drawnSeq.end() || uploaded->second > drawn->second);
        if (!(texture || host) || !uploadedLast)
        {
            m.sourceTarget = at->second;
            return true;
        }
        ++s.counts.texturesOverTargets;
    }
    if (host)
    {
        if (psm == 0x01u) // CT24: its alpha is TEXA's, not kept here
            return false;
        m.texture = hostTexture(s, *host, t);
    }
    else if (texture)
        m.texture = tex->second.second;
    else
        return false;
    if (indexedPsm(psm))
    {
        if (t.csa != 0u)
            return false;
        const uint32_t entries = (psm == kT8 || psm == 0x1Bu) ? 256u : 16u;
        const auto p = s.residentPalette.find(t.cbp);
        State::HostImage *hostClut = hostImageFor(s, t.cbp, t.cpsm & 0x3Fu, 0u, true);
        if (hostClut && p != s.residentPalette.end())
        {
            const auto taken = s.takenPaletteSeq.find(t.cbp);
            if (taken != s.takenPaletteSeq.end() && taken->second > hostClut->seq)
                hostClut = nullptr;
        }
        if (hostClut)
            m.palette = hostPalette(s, *hostClut, t.cbp, entries);
        else if (p != s.residentPalette.end())
            m.palette = p->second;
        if (m.palette == 0u)
            return false;
    }
    return m.texture != 0u;
}

namespace
{
// Locked. What the producer holds at a GS address, for the logs.
std::string holdingAt(State &s, uint32_t base)
{
    std::string out;
    char buf[96];
    if (const auto t = s.residentTexture.find(base); t != s.residentTexture.end())
    {
        std::snprintf(buf, sizeof(buf), " texture psm %02x id %u (taken seq %llu)", t->second.first, t->second.second,
                      (unsigned long long)(s.takenSeq.count(base) ? s.takenSeq[base] : 0u));
        out += buf;
    }
    if (const auto t = s.targetAt.find(base); t != s.targetAt.end())
    {
        std::snprintf(buf, sizeof(buf), " target %u (drawn seq %llu)", t->second,
                      (unsigned long long)(s.drawnSeq.count(base) ? s.drawnSeq[base] : 0u));
        out += buf;
    }
    for (const auto &[key, image] : s.hostImages)
        if (key.first == base)
        {
            std::snprintf(buf, sizeof(buf), " host image psm %02x dbw %u h %u", key.second, image.dbw, image.height);
            out += buf;
        }
    if (const auto t = s.textureAt.find(base); t != s.textureAt.end())
    {
        std::snprintf(buf, sizeof(buf), " (game thread: texture psm %02x id %u)", t->second.first, t->second.second);
        out += buf;
    }
    return out.empty() ? " nothing" : out;
}

// Locked. Texels of GS memory at a base as one format, in buffer rows:
// the host image there or the resident texture, whichever was written
// last (as sourceOf). Bytes a texel as the record keeps them (RGBA8 for
// the 16-bit formats' textures, raw for their host images).
struct Plane
{
    std::vector<uint8_t> *pixels = nullptr; // host image: written in place
    const State::Kept *kept = nullptr;      // texture record: remade
    State::HostImage *host = nullptr;
    uint32_t stride = 0u, height = 0u, bytesPer = 0u;
};
Plane planeAt(State &s, uint32_t base, uint32_t psm, uint32_t bufferWidth)
{
    Plane p;
    State::HostImage *host = nullptr;
    if (const auto at = s.hostImages.find({base, psm});
        at != s.hostImages.end() && at->second.dbw == std::max(bufferWidth, 1u))
        host = &at->second;
    const auto resident = s.residentTexture.find(base);
    const State::Kept *kept = nullptr;
    if (resident != s.residentTexture.end() && resident->second.first == psm)
        if (const auto k = s.texels.find(resident->second.second); k != s.texels.end() && k->second.data)
            kept = &k->second;
    if (host && kept)
    {
        const auto taken = s.takenSeq.find(base);
        if (taken != s.takenSeq.end() && taken->second > host->seq)
            host = nullptr;
    }
    if (host)
    {
        p.host = host;
        p.pixels = &host->pixels;
        p.stride = host->dbw * 64u;
        p.height = host->height;
        p.bytesPer = psm == kCT32 ? 4u : (psm == kCT16 || psm == kCT16S) ? 2u : 1u;
    }
    else if (kept)
    {
        p.kept = kept;
        p.stride = kept->width;
        p.height = kept->height;
        p.bytesPer = kept->indexed ? 1u : 4u;
    }
    return p;
}

// Locked. A local copy (TRXDIR 2) done on what the producer holds: between
// the same format, from a host image or texture into one, the
// destination's texture made again with the rectangle written (clipped to
// both). Copies between formats reinterpret GS memory's layout and are
// counted, not done (docs/NATIVE-PIPELINE.md step 6).
void mirrorCopy(State &s, uint32_t sbp, uint32_t sbw, uint32_t spsm, uint32_t sx, uint32_t sy, uint32_t dbp,
                uint32_t dbw, uint32_t dpsm, uint32_t dx, uint32_t dy, uint32_t width, uint32_t height)
{
    spsm &= 0x3Fu;
    dpsm &= 0x3Fu;
    if (spsm != dpsm)
    {
        ++s.counts.copiesOtherFormat;
        return;
    }
    const Plane from = planeAt(s, sbp, spsm, sbw);
    if (!from.pixels && !from.kept)
    {
        ++s.counts.copiesNoSource;
        return;
    }
    Plane to = planeAt(s, dbp, dpsm, dbw);
    if ((!to.pixels && !to.kept) || to.bytesPer != from.bytesPer)
    {
        ++s.counts.copiesNoDestination;
        return;
    }
    const uint8_t *src = from.pixels ? from.pixels->data() : from.kept->data->data();
    const size_t srcSize = from.pixels ? from.pixels->size() : from.kept->data->size();
    // A copy of the source's rows first: source and destination may be one.
    const uint32_t w = std::min({width, sx < from.stride ? from.stride - sx : 0u, dx < to.stride ? to.stride - dx : 0u});
    const uint32_t h = std::min({height, sy < from.height ? from.height - sy : 0u,
                                 dy < (to.pixels ? 2048u : to.height) ? (to.pixels ? 2048u : to.height) - dy : 0u});
    if (w == 0u || h == 0u)
    {
        ++s.counts.copiesNoSource;
        return;
    }
    const uint32_t bpp = from.bytesPer;
    std::vector<uint8_t> rect(size_t(w) * h * bpp);
    for (uint32_t y = 0; y < h; ++y)
    {
        const size_t at = (size_t(sy + y) * from.stride + sx) * bpp;
        if (at + size_t(w) * bpp <= srcSize)
            std::memcpy(rect.data() + size_t(y) * w * bpp, src + at, size_t(w) * bpp);
    }
    if (to.pixels)
    {
        State::HostImage &image = *to.host;
        if (dy + h > image.height)
        {
            image.height = dy + h;
            image.pixels.resize(size_t(image.height) * to.stride * bpp, uint8_t(0));
        }
        for (uint32_t y = 0; y < h; ++y)
            std::memcpy(image.pixels.data() + (size_t(dy + y) * to.stride + dx) * bpp,
                        rect.data() + size_t(y) * w * bpp, size_t(w) * bpp);
        ++image.version;
        image.seq = s.uploadedSeq[dbp] = ++s.sequence;
        ++s.counts.copiesMirrored;
        return;
    }
    auto out = std::make_shared<std::vector<uint8_t>>(*to.kept->data);
    for (uint32_t y = 0; y < h; ++y)
    {
        const size_t at = (size_t(dy + y) * to.stride + dx) * bpp;
        if (at + size_t(w) * bpp <= out->size())
            std::memcpy(out->data() + at, rect.data() + size_t(y) * w * bpp, size_t(w) * bpp);
    }
    const uint32_t texW = to.kept->width, texH = to.kept->height;
    const bool indexed = to.kept->indexed;
    auto resident = s.residentTexture.find(dbp);
    const uint64_t hash = imageHash(out->data(), out->size());
    const uint64_t key = keyOf(hash, dpsm | 0x400u, texW, texH);
    native::Id id = 0u;
    if (const auto known = s.textureIds.find(key); known != s.textureIds.end())
        id = known->second;
    else
    {
        native::Texture record;
        record.width = static_cast<uint16_t>(texW);
        record.height = static_cast<uint16_t>(texH);
        record.format = indexed ? native::PixelFormat::Index8 : native::PixelFormat::Rgba8;
        record.id = id = s.nextTexture++;
        if (dumpingTextures())
            s.keptTextures[record.id] = {out, record.width, record.height, indexed};
        s.texels[record.id] = {out, record.width, record.height, indexed};
        record.texels = std::move(out);
        s.textureIds[key] = record.id;
        s.textureKeys[record.id] = key;
        native::push(std::move(record));
    }
    resident->second.second = id;
    s.uploadedSeq[dbp] = s.takenSeq[dbp] = ++s.sequence;
    ++s.counts.copiesMirrored;
}
} // namespace

void noteLocalCopy(uint32_t sbp, uint32_t sbw, uint32_t spsm, uint32_t sx, uint32_t sy, uint32_t dbp, uint32_t dbw,
                   uint32_t dpsm, uint32_t dx, uint32_t dy, uint32_t width, uint32_t height)
{
    if (!native::enabled())
        return;
    State &s = state();
    std::lock_guard lock(s.mutex);
    static uint32_t told = 0u;
    if (told < 8u)
    {
        ++told;
        std::fprintf(stderr,
                 "[native-copy] SBP %04x SBW %u SPSM %02x (%u,%u) -> DBP %04x DBW %u DPSM %02x (%u,%u) %ux%u, seq "
                 "%llu\n  source:%s\n  destination:%s\n",
                 sbp, sbw, spsm, sx, sy, dbp, dbw, dpsm, dx, dy, width, height, (unsigned long long)s.sequence,
                 holdingAt(s, sbp).c_str(), holdingAt(s, dbp).c_str());
    }
    s.copiedTo.insert(dbp);
    mirrorCopy(s, sbp, sbw, spsm, sx, sy, dbp, dbw, dpsm, dx, dy, width, height);
}

void hostUpload(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                const uint8_t *data, uint32_t bytes)
{
    if (!native::enabled())
        return;
    State &s = state();
    std::lock_guard lock(s.mutex);
    const uint32_t psm = dpsm & 0x3Fu, bits = hostBits(psm);
    dbw = std::max(dbw, 1u);
    const uint32_t stride = dbw * 64u;
    const uint64_t need = (uint64_t(width) * height * bits + 7u) / 8u;
    ++s.counts.hostUploads;
    if (bits == 0u || width == 0u || height == 0u || x + width > stride || y + height > 2048u || !data ||
        bytes < need)
    {
        ++s.counts.hostRefused;
        return;
    }
    s.counts.hostBytes += need;
    // What it overwrites: an image of another format whose memory and bits
    // it shares is gone (T4HL and T4HH share a word, not its bits).
    const uint64_t from = uint64_t(dbp) * 256u, to = from + hostSpan(psm, dbw, y + height);
    for (auto it = s.hostImages.begin(); it != s.hostImages.end();)
    {
        const State::HostImage &other = it->second;
        const uint64_t otherFrom = uint64_t(it->first.first) * 256u;
        const uint64_t otherTo = otherFrom + hostSpan(other.psm, other.dbw, other.height);
        const uint32_t a = wordBits(psm), b = wordBits(other.psm);
        const bool shares = otherFrom < to && from < otherTo && (a == 0u || b == 0u || (a & b) != 0u);
        if (shares && !(it->first.first == dbp && other.psm == psm))
            it = s.hostImages.erase(it);
        else
            ++it;
    }
    State::HostImage &image = s.hostImages[{dbp, psm}];
    if (image.dbw != dbw || image.psm != psm)
    {
        image = {};
        image.dbw = dbw;
        image.psm = psm;
    }
    const uint32_t bytesPer = bits >= 16u ? bits / 8u : 1u;
    if (y + height > image.height)
    {
        image.height = y + height;
        image.pixels.resize(size_t(stride) * image.height * bytesPer, 0u);
    }
    for (uint32_t row = 0; row < height; ++row)
    {
        uint8_t *dst = image.pixels.data() + (size_t(y + row) * stride + x) * bytesPer;
        if (bits >= 8u)
            std::memcpy(dst, data + size_t(row) * width * bytesPer, size_t(width) * bytesPer);
        else
            for (uint32_t col = 0; col < width; ++col)
            {
                const size_t i = size_t(row) * width + col; // low nibble first
                dst[col] = (data[i / 2u] >> ((i & 1u) * 4u)) & 0x0Fu;
            }
    }
    ++image.version;
    image.seq = s.uploadedSeq[dbp] = ++s.sequence;
}

bool piece(const GSNativeMesh &mesh, const GSDrawState *drawState, bool texels)
{
    if (!native::enabled())
        return false;
    State &s = state();
    std::lock_guard lock(s.mutex);
    forgetEvicted(s);
    ++s.counts.pieces;
    if (!drawState)
    {
        ++s.counts.piecesNoState;
        return false;
    }
    const GSContext &c = drawState->context;
    const GSNativeMesh::Header &h = mesh.header;
    native::MeshDraw draw;
    const uint32_t frameBase = c.frame.fbp * 32u;
    uint32_t seqKey = frameBase; // the buffer's, or its narrow view's
    const bool view = narrow(s, frameBase, c.frame.fbw);
    if (view)
    {
        seqKey = viewKey(frameBase, c.frame.fbw);
        draw.target = viewTarget(s, frameBase, c.frame.fbw, c.scissor.x1 + 1u, c.scissor.y1 + 1u);
        ++s.counts.viewWrites;
    }
    else
        draw.target = s.targetAt.count(frameBase)
                          ? targetFor(s, frameBase, c.scissor.x1 + 1u, c.scissor.y1 + 1u, c.frame.psm)
                          : targetFor(s, frameBase, std::max(c.frame.fbw, 1u) * 64u, c.scissor.y1 + 1u, c.frame.psm);
    if (draw.target == 0u)
    {
        ++s.counts.piecesNoTarget;
        return false;
    }
    // A CT16 copy of a 32-bit buffer onto itself (shifted 8 pixels: on the
    // GS's memory a pixel's RG half lands on its BA half): green into alpha,
    // as the colour filter's kGreenToAlpha op. The shadow map's blur ends so
    // (2a00 at FBW 1): the decal that projects it reads that alpha.
    if (drawState->prim.tme && (c.tex0.psm & 0x3Fu) == kCT16 && (c.frame.psm & 0x3Fu) == kCT16 &&
        c.tex0.tbp0 == frameBase && c.tex0.tbw == c.frame.fbw)
    {
        native::Material &g = draw.material;
        g.sourceTarget = draw.target;
        g.textureWidth = g.textureHeight = 1u;
        g.function = native::TextureFunction::Decal;
        g.textureAlpha = true;
        g.shuffle = native::ChannelShuffle::GreenToAlpha;
        g.colorWrite = 0x8u;
        g.known = true;
        const float x1 = float(std::min<uint32_t>(std::max(c.frame.fbw, 1u) * 64u, c.scissor.x1 + 1u));
        const float y1 = float((c.scissor.y1 + 1u) / 2u); // the CT16 view is twice the 32-bit rows
        const float corners[4][2] = {{0.0f, 0.0f}, {x1, 0.0f}, {0.0f, y1}, {x1, y1}};
        native::Vertex quadVerts[4];
        for (int v = 0; v < 4; ++v)
        {
            native::Vertex &out = quadVerts[v];
            out.position[0] = out.uv[0] = corners[v][0];
            out.position[1] = out.uv[1] = corners[v][1];
            for (int ch = 0; ch < 4; ++ch)
                out.color[ch] = 128.0f;
        }
        static constexpr uint32_t kQuadIndices[6] = {0u, 1u, 2u, 1u, 3u, 2u};
        draw.scissor = {0, 0, int32_t(x1), int32_t(y1)};
        draw.fog[0] = draw.fog[1] = 255.0f;
        ++s.counts.piecesMade;
        ++s.counts.opsGreenToAlpha;
        s.drawnSeq[seqKey] = ++s.sequence;
        native::pushMesh(std::move(draw), quadVerts, 4u, kQuadIndices, 6u);
        return true;
    }
    native::Material &m = draw.material;
    bool known = true;
    uint32_t why = 0u; // RG_NATIVE_UNKNOWN_LOG: 1 source psm, 2 clamp, 4 blend, 8 FBA, 16 write mask, 32 fog
    if (drawState->prim.tme)
    {
        if (!sourceOf(s, c.tex0, m))
        {
            ++s.counts.piecesNoSource;
            if (s.targetAt.count(c.tex0.tbp0 & ~31u))
                ++s.counts.piecesSubTarget;
            // The first few, by what they read (docs/NATIVE-PIPELINE.md step 6).
            static std::vector<uint64_t> told;
            const uint64_t what = (uint64_t(c.tex0.tbp0) << 32) | (uint64_t(c.tex0.psm & 0x3Fu) << 24) | c.tex0.cbp;
            if (told.size() < 12u && std::find(told.begin(), told.end(), what) == told.end())
            {
                told.push_back(what);
                const bool texture = s.residentTexture.count(c.tex0.tbp0) != 0u;
                std::fprintf(stderr,
                             "[native-producer] a 2D piece's source is unknown: TBP0 %05x PSM %02x CBP %05x CSA %u "
                             "%ux%u, %s, %zu vertices\n",
                             c.tex0.tbp0, c.tex0.psm & 0x3Fu, c.tex0.cbp, c.tex0.csa, 1u << c.tex0.tw,
                             1u << c.tex0.th,
                             texture ? "a texture of another format or no palette there" : "nothing uploaded there",
                             mesh.vertices.size());
            }
            return false;
        }
        if (m.sourceTarget)
            ++s.counts.piecesFromTarget;
        // A buffer read as CT24 (the character layers are, by the scene):
        // the GS takes its alpha from TEXA, not the buffer, 0 for black
        // texels with AEM. A 16-bit view of a 32-bit buffer has no meaning
        // here yet.
        if ((m.sourceTarget || m.texture) && (c.tex0.psm & 0x3Fu) == 0x01u)
        {
            m.fixedTextureAlpha = drawState->texa.ta0;
            m.alphaZeroOnBlack = drawState->texa.aem;
            ++s.counts.piecesCt24;
        }
        else if (m.sourceTarget && (c.tex0.psm & 0x3Fu) != 0x00u)
        {
            known = false;
            why |= 1u;
        }
        m.textureWidth = texels ? 1u : static_cast<uint16_t>(1u << std::min<uint32_t>(c.tex0.tw, 10u));
        m.textureHeight = texels ? 1u : static_cast<uint16_t>(1u << std::min<uint32_t>(c.tex0.th, 10u));
        m.linear = drawState->linearFilter;
        const uint32_t wms = static_cast<uint32_t>(c.clamp & 3u), wmt = static_cast<uint32_t>((c.clamp >> 2) & 3u);
        m.clampU = wms != 0u;
        m.clampV = wmt != 0u;
        // Region clamp and repeat (a tile of a sheet): the renderer's.
        m.wrapU = static_cast<uint8_t>(wms);
        m.wrapV = static_cast<uint8_t>(wmt);
        m.regionU[0] = static_cast<uint16_t>((c.clamp >> 4) & 0x3FFu);
        m.regionU[1] = static_cast<uint16_t>((c.clamp >> 14) & 0x3FFu);
        m.regionV[0] = static_cast<uint16_t>((c.clamp >> 24) & 0x3FFu);
        m.regionV[1] = static_cast<uint16_t>((c.clamp >> 34) & 0x3FFu);
        if ((wms > 1u || wmt > 1u) && m.sourceTarget)
        {
            known = false; // a target's region: not fetched so
            why |= 2u;
        }
        static constexpr native::TextureFunction functions[4] = {
            native::TextureFunction::Modulate, native::TextureFunction::Decal, native::TextureFunction::Highlight,
            native::TextureFunction::Highlight2};
        m.function = functions[c.tex0.tfx & 3u];
        m.textureAlpha = c.tex0.tcc != 0u;
    }
    if (drawState->prim.abe)
        if (!blendOf(c.alpha, m))
        {
            known = false;
            why |= 4u;
        }
    testOf(c.test, c.zbuf.zmask, m);
    if (c.fba & 1u)
    {
        known = false;
        why |= 8u;
    }
    const uint32_t mask = c.frame.fbmsk;
    m.colorWrite = 0u;
    for (uint32_t ch = 0; ch < 4u; ++ch)
    {
        const uint32_t bits = (mask >> (ch * 8u)) & 0xFFu;
        if (bits == 0u)
            m.colorWrite |= static_cast<uint8_t>(1u << ch);
        else if (bits != 0xFFu)
        {
            known = false;
            why |= 16u;
        }
    }
    if (view)
    {
        m.depthTest = native::Compare::Always; // a view has no depth of its own
        m.depthWrite = false;
    }
    if (m.depthTest != native::Compare::Always || m.depthWrite)
    {
        draw.depthTarget = depthTarget(s, c.zbuf.zbp * 32u, frameBase, draw.target);
        draw.camera = s.lastCamera;
    }

    // build2D's encoding: a fogged piece has w = 1 + F / 255 with x, y (and
    // texel UVs) multiplied by it; positions keep XYOFFSET; the Z is `depth`.
    const bool fogged = h.matrix[2][3] == 1.0f && h.matrix[3][3] == 0.0f;
    if (fogged)
    {
        ++s.counts.piecesFogged; // its F per vertex (Vertex::fog)
    }
    const float ofx = static_cast<float>(c.xyoffset.ofx) / 16.0f;
    const float ofy = static_cast<float>(c.xyoffset.ofy) / 16.0f;
    thread_local std::vector<native::Vertex> pieceVerts;
    const size_t vcount = mesh.vertices.size();
    pieceVerts.resize(vcount);
    for (size_t k = 0; k < vcount; ++k)
    {
        const GSNativeMesh::Vertex &in = mesh.vertices[k];
        native::Vertex &out = pieceVerts[k];
        const float w = fogged && in.z != 0.0f ? in.z : 1.0f;
        out.position[0] = in.x / w - ofx;
        out.position[1] = in.y / w - ofy;
        out.position[2] = in.depth >= 0.0f ? in.depth : 0.0f;
        out.uv[0] = fogged && texels ? in.u / w : in.u;
        out.uv[1] = fogged && texels ? in.v / w : in.v;
        out.color[0] = in.r;
        out.color[1] = in.g;
        out.color[2] = in.b;
        out.color[3] = in.a;
        // build2D's fogged form: w = 1 + (F + 0.25) / 255.
        out.fog = fogged ? std::clamp((w - 1.0f) * 255.0f - 0.25f, 0.0f, 255.0f) : 255.0f;
    }
    const uint32_t count = static_cast<uint32_t>(vcount) / 3u * 3u;
    thread_local std::vector<uint32_t> pieceIndices;
    if (pieceIndices.size() < count)
    {
        const uint32_t prev = static_cast<uint32_t>(pieceIndices.size());
        pieceIndices.resize(count);
        for (uint32_t k = prev; k < count; ++k)
            pieceIndices[k] = k;
    }
    draw.scissor = {c.scissor.x0, c.scissor.y0, c.scissor.x1 + 1, c.scissor.y1 + 1};
    draw.fog[0] = draw.fog[1] = 255.0f; // a model's F: none (the vertices carry theirs)
    m.fog = fogged;
    draw.fogColor[0] = drawState->fogR;
    draw.fogColor[1] = drawState->fogG;
    draw.fogColor[2] = drawState->fogB;
    m.known = known;
    static const bool logUnknown = std::getenv("RG_NATIVE_UNKNOWN_LOG") != nullptr;
    if (why && logUnknown)
    {
        static uint64_t seen = 0u;
        if (!(seen & (1ull << why)))
        {
            seen |= 1ull << why;
            std::fprintf(stderr,
                         "[unknown] why %x: frame fbp %x psm %x fbmsk %08x fba %llx tex0 tbp %x psm %x tfx %u tcc %u "
                         "clamp %llx alpha %llx test %llx texa %u/%d\n",
                         why, c.frame.fbp, c.frame.psm, c.frame.fbmsk, (unsigned long long)c.fba, c.tex0.tbp0,
                         c.tex0.psm, c.tex0.tfx, c.tex0.tcc, (unsigned long long)c.clamp,
                         (unsigned long long)c.alpha, (unsigned long long)c.test, drawState->texa.ta0,
                         int(drawState->texa.aem));
        }
    }
    ++s.counts.piecesMade;
    if (draw.target != s.layer || s.layer == 0u) // a routed draw leaves the buffer as it was
        s.drawnSeq[seqKey] = ++s.sequence;
    native::pushMesh(std::move(draw), pieceVerts.data(), static_cast<uint32_t>(vcount), pieceIndices.data(), count);
    return true;
}

void noteEffect(const GSNativeEffect &e)
{
    if (!native::enabled())
        return;
    State &s = state();
    std::lock_guard lock(s.mutex);
    ++s.counts.effects[e.command < 5u ? e.command : 7u];
    if (e.command != GSNativeEffect::kSprites && e.command != GSNativeEffect::kObjectTail)
        return;
    const auto bufferIs = [&](uint32_t index, bool &scene, bool &declared) {
        scene = declared = false;
        if (index >= e.bufferCount)
            return;
        const auto at = s.targetAt.find(e.buffers[index].base);
        declared = at != s.targetAt.end();
        scene = declared && at->second == kSceneTarget;
    };
    for (uint32_t k = 0; k < e.opCount && k < GSNativeEffect::kMaxOps; ++k)
    {
        const GSNativeEffect::Op &op = e.ops[k];
        ++s.counts.effectOps;
        bool scene, declared;
        bufferIs(op.target, scene, declared);
        ++(scene ? s.counts.opsIntoScene : declared ? s.counts.opsIntoDeclared : s.counts.opsIntoUndeclared);
        if (op.source < 0)
        {
            ++s.counts.opsFromNothing;
            continue;
        }
        const uint32_t source = static_cast<uint32_t>(op.source);
        if (source < e.bufferCount && e.buffers[source].layer)
        {
            ++s.counts.opsFromLayer;
            continue;
        }
        bufferIs(source, scene, declared);
        if (declared)
            ++s.counts.opsFromTarget;
        else if (source < e.bufferCount && s.residentTexture.count(e.buffers[source].base))
            ++s.counts.opsFromTexture;
        else
            ++s.counts.opsFromUnknown;
    }
}

namespace
{
// Locked. A window-space rectangle into `target` (x1, y1 exclusive): a clear
// to transparent black, or, with `source`, that target's same pixels copied.
void pushRectDraw(native::Id target, const int32_t box[4], native::Id source)
{
    native::MeshDraw draw;
    draw.target = target;
    native::Material &m = draw.material;
    if (source != 0u)
    {
        m.sourceTarget = source;
        m.textureWidth = m.textureHeight = 1u; // texel UVs
        m.function = native::TextureFunction::Decal;
        m.textureAlpha = true;
    }
    m.colorWrite = 0xFu;
    m.known = true;
    const float x0 = float(box[0]), y0 = float(box[1]), x1 = float(box[2]), y1 = float(box[3]);
    const float corners[4][2] = {{x0, y0}, {x1, y0}, {x0, y1}, {x1, y1}};
    native::Vertex verts[4];
    for (int v = 0; v < 4; ++v)
    {
        native::Vertex &out = verts[v];
        out.position[0] = out.uv[0] = corners[v][0];
        out.position[1] = out.uv[1] = corners[v][1];
        for (float &c : out.color)
            c = source != 0u ? 128.0f : 0.0f;
    }
    static constexpr uint32_t kQuadIndices[6] = {0u, 1u, 2u, 1u, 3u, 2u};
    draw.scissor = {box[0], box[1], box[2], box[3]};
    draw.fog[0] = draw.fog[1] = 255.0f;
    native::pushMesh(std::move(draw), verts, 4u, kQuadIndices, 6u);
}

// Locked. Step 5c: the object layer commands (gs_types.h's kRouteLayer ...):
// an object's draws into the buffer go to the layer, cleared over its box
// when it is routed; its tail's sprites read the layer (effect() below).
// Tails are drawn in order, so kComposite has nothing left to do.
bool layerCommand(State &s, const GSNativeEffect &e)
{
    switch (e.command)
    {
    case GSNativeEffect::kRouteLayer:
    {
        if (e.bufferCount == 0u)
            return true;
        const uint32_t base = e.buffers[0].base;
        const uint32_t width = std::max(e.buffers[0].fbw, 1u) * 64u;
        const auto declared = s.targets.find(base);
        const uint32_t height = declared != s.targets.end() ? declared->second.height : 448u;
        s.routing = false; // the buffer itself, for its size
        targetForUnrouted(s, base, width, height, 0u);
        const native::Id layer = layerTarget(s, declared != s.targets.end() ? declared->second.width : width, height);
        s.layerBox[0] = std::max<int32_t>(e.box[0], 0);
        s.layerBox[1] = std::max<int32_t>(e.box[1], 0);
        s.layerBox[2] = std::min<int32_t>(e.box[2], s.layerWidth);
        s.layerBox[3] = std::min<int32_t>(e.box[3], s.layerHeight);
        if (s.layerBox[2] > s.layerBox[0] && s.layerBox[3] > s.layerBox[1])
            pushRectDraw(layer, s.layerBox, 0u);
        s.routing = true;
        s.routeBase = base;
        ++s.counts.layersRouted;
        return true;
    }
    case GSNativeEffect::kRouteEnd:
        s.routing = false;
        return true;
    case GSNativeEffect::kComposite:
        return true;
    case GSNativeEffect::kObjectTail:
        // Without sprites: an object with nothing to lay over, or one whose
        // tail stays packets, which read the buffer: the layer goes back
        // into it first.
        if (e.bufferCount != 0u && s.layer != 0u && s.layerBox[2] > s.layerBox[0] && s.layerBox[3] > s.layerBox[1])
        {
            const uint32_t base = e.buffers[0].base;
            const native::Id into = targetForUnrouted(s, base, s.layerWidth, s.layerHeight, 0u);
            if (into == 0u)
                return false;
            pushRectDraw(into, s.layerBox, s.layer);
            s.drawnSeq[base] = ++s.sequence;
            ++s.counts.tailsBack;
        }
        else
            ++s.counts.tailsEmpty;
        return true;
    default:
        return false;
    }
}
} // namespace

namespace
{
// A thin glow around a boosted character, from its own silhouette at the
// frame's resolution: the sprite that lays it over the frame, drawn first
// shifted a few pixels each way, additive and white where the character is;
// the character's own sprites follow and cover its inside, so only what sticks
// out of it stays. (The game's glow mask is 64x64 for the whole frame: a texel
// of it is 8 pixels, too coarse to be thin.)
void outlineSprite(State &s, const native::MeshDraw &base, const std::array<native::Vertex, 4> &baseVerts)
{
    static const float width = [] {
        const char *v = std::getenv("RG_NATIVE_AURA_PX");
        return v ? static_cast<float>(std::atof(v)) : 2.0f;
    }();
    static const float gain = [] {
        const char *v = std::getenv("RG_NATIVE_AURA_GAIN");
        return std::clamp(v ? static_cast<float>(std::atof(v)) : 140.0f, 0.0f, 255.0f);
    }();
    if (width <= 0.0f || gain <= 0.0f || !base.material.sourceTarget)
        return;
    static const float dirs[8][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}, {0.7f, 0.7f}, {-0.7f, 0.7f}, {0.7f, -0.7f}, {-0.7f, -0.7f}};
    // Four rings: bright close to the character, fainter and fainter further out.
    static const float rings[4][2] = {{0.7f, 1.0f}, {1.4f, 0.55f}, {2.2f, 0.3f}, {3.0f, 0.14f}};
    static constexpr uint32_t kQuadIndices[6] = {0u, 1u, 2u, 1u, 3u, 2u};
    for (const auto &ring : rings)
    for (const auto &dir : dirs)
    {
        native::MeshDraw copy = base;
        native::Material &m = copy.material;
        m.function = native::TextureFunction::Highlight2; // rgb from the vertex alpha, alpha the layer's
        m.textureAlpha = true;
        m.linear = true;
        m.blending = true;
        m.srcFactor = native::BlendFactor::SrcAlpha;
        m.dstFactor = native::BlendFactor::One;
        m.blendOp = native::BlendOp::Add;
        m.alphaTest = native::Compare::Always;
        m.colorWrite = 0x7u;
        m.known = true;
        std::array<native::Vertex, 4> copyVerts = baseVerts;
        for (native::Vertex &v : copyVerts)
        {
            v.position[0] += dir[0] * width * ring[0];
            v.position[1] += dir[1] * width * ring[0];
            v.color[0] = v.color[1] = v.color[2] = 0.0f;
            v.color[3] = gain * ring[1] / 5.0f; // the copies add up
        }
        native::pushMesh(std::move(copy), copyVerts.data(), 4u, kQuadIndices, 6u);
    }
    ++s.counts.outlinesMade;
}
} // namespace

bool effect(const GSNativeEffect &e)
{
    if (!native::enabled())
        return false;
    const bool tail = e.command == GSNativeEffect::kObjectTail && e.opCount != 0u;
    if (e.command != GSNativeEffect::kSprites && !tail)
    {
        if (e.command < GSNativeEffect::kRouteLayer || e.command > GSNativeEffect::kComposite)
            return false;
        State &s = state();
        std::lock_guard lock(s.mutex);
        return layerCommand(s, e);
    }
    // A CT24 read whose TEXA the effect's packets did not set (kTexaFromGs)
    // takes the draw-state mirror's, the GS's at this point; read before
    // this file's lock.
    uint32_t gsTexa = 0u;
    for (uint32_t k = 0; k < std::min<uint32_t>(e.opCount, GSNativeEffect::kMaxOps); ++k)
        if (e.ops[k].flags & GSNativeEffect::kTexaFromGs)
        {
            const GSDrawState mirror = rg::drawstate::current();
            gsTexa = mirror.texa.ta0 | (mirror.texa.aem ? 0x8000u : 0u);
            break;
        }
    State &s = state();
    std::lock_guard lock(s.mutex);
    forgetEvicted(s);
    const auto refuse = [&](uint64_t &why) {
        ++why;
        ++s.counts.effectsRefused;
        return false;
    };
    // Everything is resolved before anything is sent: an effect is the
    // renderer's or the GS's, never split between them.
    const uint32_t ops = std::min<uint32_t>(e.opCount, GSNativeEffect::kMaxOps);
    struct MadeOp
    {
        native::MeshDraw draw;
        std::array<native::Vertex, 4> verts;
        uint32_t base = 0u;
    };
    thread_local std::vector<MadeOp> made;
    made.clear();
    // An object tail that also copies its silhouette into the 64x64 glow mask
    // (buffer 03f80) is a boosted character: its main sprite, laid over the
    // frame, is outlined below.
    bool glowMask = false;
    int mainSprite = -1;
    for (uint32_t k = 0; k < ops; ++k)
    {
        const GSNativeEffect::Op &op = e.ops[k];
        if (op.target >= e.bufferCount)
            return refuse(s.counts.opsNoTarget);
        // CBlurTexBlur (the glow behind a character) adds the last frame's
        // 64x64 mask, moved a texel and faded by a tenth, back into its own
        // buffer (03f80) from 02a00's corner. Drawn so, the mask's trail
        // grows into a wide smear that lights the floor (the Lightning Sword
        // aura); the GS's frame has none. Left out.
        // CBlurDraw's last sprite lays the previous frame masked by that 64x64
        // buffer (02a40, fbw 8) over the scene a pixel or two off (in cutscenes
        // with the -32px letterbox shift, a stuck 03f80 mask causes recursive
        // doubling across the whole image): left out too, the aura is outlined
        // from the character's own silhouette instead (outlineSprite).
        static const bool cblurGame = std::getenv("RG_NATIVE_CBLUR_GAME") != nullptr;
        if (!cblurGame && !tail && op.source >= 0 && static_cast<uint32_t>(op.source) < e.bufferCount &&
            (op.flags & GSNativeEffect::kBlend))
        {
            const GSNativeEffect::Buffer &src = e.buffers[op.source];
            const GSNativeEffect::Buffer &dst = e.buffers[op.target];
            const bool toScene = dst.base == 0u || (s.sceneBaseKnown && dst.base == s.sceneBase);
            const bool cblurTrail = src.base == 0x2A00u && src.fbw == 1u &&
                                    ((dst.base == 0x3F80u && dst.fbw == 1u) || toScene);
            const bool cblurOverlay = src.base == 0x2A40u && src.fbw == 8u && !src.layer && toScene;
            if (cblurTrail || cblurOverlay)
            {
                ++s.counts.opsTrailSkipped;
                continue;
            }
        }
        const GSNativeEffect::Buffer &into = e.buffers[op.target];
        const native::Id target = targetFor(s, into.base, into.width ? into.width : std::max(into.fbw, 1u) * 64u,
                                            into.height, into.psm);
        if (target == 0u)
            return refuse(s.counts.opsNoTarget);
        const bool greenToAlpha = (op.flags & GSNativeEffect::kGreenToAlpha) != 0u;
        native::MeshDraw draw;
        draw.target = target;
        native::Material &m = draw.material;
        bool known = true;
        if (greenToAlpha)
        {
            // The target's own pixels (the renderer reads a copy), alpha's
            // bits 2-7 from green's, only alpha written.
            ++s.counts.opsGreenToAlpha;
            ++s.counts.opsFeedback;
            m.sourceTarget = target;
            m.textureWidth = m.textureHeight = 1u;
            m.function = native::TextureFunction::Decal;
            m.textureAlpha = true;
            m.shuffle = native::ChannelShuffle::GreenToAlpha;
        }
        else if (op.source >= 0)
        {
            const uint32_t source = static_cast<uint32_t>(op.source);
            if (source >= e.bufferCount)
                return refuse(s.counts.opsNoSource);
            // A tail's sprite from the object's layer (step 5c).
            const bool fromLayer = e.buffers[source].layer != 0u;
            if (fromLayer && (!tail || s.layer == 0u))
                return refuse(s.counts.opsLayer);
            const auto from = fromLayer ? s.targetAt.end() : s.targetAt.find(e.buffers[source].base);
            if (fromLayer)
                m.sourceTarget = s.layer;
            else if (from == s.targetAt.end())
                return refuse(s.counts.opsNoSource);
            if (!fromLayer)
            {
                if (from->second == draw.target)
                    ++s.counts.opsFeedback; // the renderer reads a copy
                m.sourceTarget = from->second;
            }
            m.textureWidth = m.textureHeight = 1u; // the op's UVs are texels
            m.linear = (op.flags & GSNativeEffect::kLinear) != 0u;
            m.function = (op.flags & GSNativeEffect::kDecal)        ? native::TextureFunction::Decal
                         : (op.flags & GSNativeEffect::kHighlight)  ? native::TextureFunction::Highlight
                         : (op.flags & GSNativeEffect::kHighlight2) ? native::TextureFunction::Highlight2
                                                                    : native::TextureFunction::Modulate;
            m.textureAlpha = (op.flags & GSNativeEffect::kTextureAlpha) != 0u;
            if (op.flags & GSNativeEffect::kCt24)
            {
                const uint32_t texa = (op.flags & GSNativeEffect::kTexaFromGs) ? gsTexa : op.texa;
                m.fixedTextureAlpha = static_cast<int16_t>(texa & 0xFFu);
                m.alphaZeroOnBlack = (texa & 0x8000u) != 0u;
            }
        }
        if (op.flags & GSNativeEffect::kBlend)
            known = blendOf(op.alpha, m) && known;
        const bool zmask = true; // the op's depth buffer is never written
        known = testOf(op.test, zmask, m) && known;
        m.colorWrite = (op.flags & GSNativeEffect::kKeepAlpha)   ? 0x7u
                       : (op.flags & GSNativeEffect::kKeepColor) ? 0x8u
                                                                 : 0xFu;
        if (greenToAlpha)
            m.colorWrite = 0x8u;
        if (m.depthTest != native::Compare::Always)
        {
            ++s.counts.opsDepth;
            const uint32_t zbp = static_cast<uint32_t>(op.zbuf & 0x1FFu) * 32u;
            draw.depthTarget = depthTarget(s, zbp, e.buffers[op.target].base, draw.target);
            draw.camera = s.lastCamera;
        }
        const float x0 = op.rect[0], y0 = op.rect[1], x1 = op.rect[2], y1 = op.rect[3];
        const float z0 = static_cast<float>(op.z[0]), z1 = static_cast<float>(op.z[1]);
        // A green-to-alpha op reads each pixel of its own rect (the colour
        // filter's carries no UVs).
        const float u0 = greenToAlpha ? x0 : op.uv[0], v0 = greenToAlpha ? y0 : op.uv[1];
        const float u1 = greenToAlpha ? x1 : op.uv[2], v1 = greenToAlpha ? y1 : op.uv[3];
        const float corners[4][5] = {{x0, y0, z0, u0, v0},
                                     {x1, y0, z1, u1, v0},
                                     {x0, y1, z0, u0, v1},
                                     {x1, y1, z1, u1, v1}};
        std::array<native::Vertex, 4> opVerts;
        for (int v = 0; v < 4; ++v)
        {
            native::Vertex &out = opVerts[v];
            out.position[0] = corners[v][0];
            out.position[1] = corners[v][1];
            out.position[2] = corners[v][2];
            out.uv[0] = corners[v][3];
            out.uv[1] = corners[v][4];
            for (int ch = 0; ch < 4; ++ch)
                out.color[ch] = op.rgba[ch];
        }
        draw.scissor = {static_cast<int32_t>(op.scissor[0]), static_cast<int32_t>(op.scissor[1]),
                        static_cast<int32_t>(op.scissor[2]) + 1, static_cast<int32_t>(op.scissor[3]) + 1};
        draw.fog[0] = draw.fog[1] = 255.0f;
        m.known = known;
        if (tail)
        {
            if (into.base == 0x3F80u)
                glowMask = true;
            else if (into.base == 0u && op.source >= 0)
                mainSprite = static_cast<int>(made.size());
        }
        made.push_back({std::move(draw), opVerts, into.base});
    }
    if (tail && glowMask && mainSprite >= 0 && static_cast<size_t>(mainSprite) < made.size())
    {
        const MadeOp &mainOp = made[static_cast<size_t>(mainSprite)];
        outlineSprite(s, mainOp.draw, mainOp.verts);
    }
    static constexpr uint32_t kQuadIndices[6] = {0u, 1u, 2u, 1u, 3u, 2u};
    for (size_t k = 0; k < made.size(); ++k)
    {
        if (made[k].draw.target != s.layer || s.layer == 0u)
            s.drawnSeq[made[k].base] = ++s.sequence;
        native::pushMesh(std::move(made[k].draw), made[k].verts.data(), 4u, kQuadIndices, 6u);
    }
    ++s.counts.effectsMade;
    if (tail)
        ++s.counts.tailsMade;
    s.counts.opsMade += made.size();
    return true;
}

uint64_t uploadHash(const uint8_t *data, size_t size)
{
    return imageHash(data, size);
}

bool pipelineOn()
{
    return native::enabled();
}

uint32_t textureAt(uint32_t tbp, uint32_t psm)
{
    State &s = state();
    std::lock_guard lock(s.mutex);
    const auto it = s.textureAt.find(tbp);
    return it != s.textureAt.end() && it->second.first == (psm & 0x3Fu) ? it->second.second : 0u;
}

uint32_t paletteAt(uint32_t cbp)
{
    State &s = state();
    std::lock_guard lock(s.mutex);
    const auto it = s.paletteAt.find(cbp);
    return it != s.paletteAt.end() ? it->second : 0u;
}

uint32_t targetAt(uint32_t base)
{
    State &s = state();
    std::lock_guard lock(s.mutex);
    const auto it = s.targetAt.find(base);
    return it != s.targetAt.end() ? it->second : 0u;
}

uint32_t captureTarget(uint32_t base)
{
    State &s = state();
    std::lock_guard lock(s.mutex);
    const auto at = s.targetAt.find(base);
    const auto declared = s.targets.find(base);
    // The display buffer is the frame shown: natively, the scene as last drawn.
    if (at == s.targetAt.end() ||
        (declared != s.targets.end() && declared->second.role == native::TargetRole::Display))
        return kSceneTarget;
    return at->second;
}

bool readDepth(uint32_t base, uint32_t psm, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
               std::vector<uint8_t> &out)
{
    if (!native::enabled())
        return false;
    psm &= 0x3Fu;
    const uint32_t bytesPerPixel = psm == 0x30u ? 4u : psm == 0x31u ? 3u : (psm == 0x32u || psm == 0x3Au) ? 2u : 0u;
    if (bytesPerPixel == 0u || width == 0u || height == 0u || width > native::kMaxDepthSide ||
        height > native::kMaxDepthSide)
        return false;
    native::DepthBlock block;
    float scale = 0.0f, offset = 0.0f;
    {
        State &s = state();
        std::lock_guard lock(s.mutex);
        ++s.depthReads;
        const auto at = s.depthAt.find(base);
        if (at != s.depthAt.end())
            block.target = at->second;
        else
            ++s.depthNoTarget;
        scale = s.lastDepthScale;
        offset = s.lastDepthOffset;
    }
    block.x = static_cast<int32_t>(x);
    block.y = static_cast<int32_t>(y);
    block.width = width;
    block.height = height;
    // Until there is an answer (or with no depth drawn there): the clear's
    // 0, as the GS's memory would hold.
    thread_local std::vector<float> depth;
    depth.assign(size_t(width) * height, 0.0f);
    if (block.target != 0u && native::readDepth(block, depth))
    {
        State &s = state();
        std::lock_guard lock(s.mutex);
        ++s.depthAnswered;
    }
    const double maximum = bytesPerPixel == 4u ? 4294967295.0 : bytesPerPixel == 3u ? 16777215.0 : 65535.0;
    out.resize(size_t(width) * height * bytesPerPixel);
    for (size_t i = 0; i < depth.size(); ++i)
    {
        // Reversed depth d is (1 - z/w) / 2 of the projection's z; the GS's
        // Z is v22 z/w + v32 through the camera's viewport.
        const float d = depth[i];
        double z = d > 0.0f ? double(scale) * (1.0 - 2.0 * double(d)) + double(offset) : 0.0;
        z = std::clamp(z, 0.0, maximum);
        const uint32_t value = static_cast<uint32_t>(z);
        for (uint32_t b = 0; b < bytesPerPixel; ++b)
            out[i * bytesPerPixel + b] = static_cast<uint8_t>(value >> (8u * b));
    }
    return true;
}

// ---- save states. The renderer's textures, palettes and targets are made
// from what the game uploads, and the GS never sees those uploads (they are
// withheld), so a state's copy of GS memory has none of them: the producer's
// tables go in the state, and a load sends the records again (a record sent
// with an id the renderer holds replaces it).
namespace
{
constexpr uint32_t kTagProducer = ps2_savestate::makeTag('N', 'P', 'R', '1');

template <typename K, typename V, typename F>
void putMap(ps2_savestate::Writer &out, const std::unordered_map<K, V> &map, F &&each)
{
    out.put<uint32_t>(static_cast<uint32_t>(map.size()));
    for (const auto &[key, value] : map)
        each(key, value);
}

uint32_t getCount(ps2_savestate::Reader &in, uint32_t limit)
{
    const uint32_t n = in.get<uint32_t>();
    if (n > limit)
        throw ps2_savestate::SaveStateError("save state native section is implausibly large");
    return n;
}
} // namespace

void saveState(ps2_savestate::Writer &out)
{
    out.tag(kTagProducer);
    if (!native::enabled())
    {
        out.put<uint8_t>(0u);
        return;
    }
    out.put<uint8_t>(1u);
    State &s = state();
    std::lock_guard lock(s.mutex);
    out.put<uint32_t>(s.nextTexture);
    out.put<uint32_t>(s.nextPalette);
    out.put<uint32_t>(s.nextTarget);
    out.put<uint32_t>(s.sceneBase);
    out.put<uint8_t>(s.sceneBaseKnown ? 1u : 0u);
    out.put<uint32_t>(s.layer);
    out.put<uint16_t>(s.layerWidth);
    out.put<uint16_t>(s.layerHeight);
    out.put<uint64_t>(s.sequence);

    // Palettes: every one whose colours are kept.
    std::vector<std::pair<uint64_t, native::Id>> palettes;
    for (const auto &[key, id] : s.paletteIds)
        if (s.paletteColors.count(id))
            palettes.emplace_back(key, id);
    out.put<uint32_t>(static_cast<uint32_t>(palettes.size()));
    for (const auto &[key, id] : palettes)
    {
        const auto &colors = *s.paletteColors[id];
        out.put<uint64_t>(key);
        out.put<uint32_t>(id);
        out.put<uint32_t>(static_cast<uint32_t>(colors.size()));
        out.bytes(colors.data(), colors.size());
    }

    // Textures: the ones GS memory still holds (the others are made again
    // when uploaded), with their contents.
    // Also the ones an upload still waiting to be taken names (saveProduced).
    std::set<native::Id> pending;
    for (const State::Produced &p : s.produced)
        if (!p.palette)
            pending.insert(p.id);
    std::vector<native::Id> textures;
    for (const auto &[id, kept] : s.texels)
        if (kept.data && s.textureKeys.count(id) && (textureNamed(s, id) || pending.count(id)))
            textures.push_back(id);
    std::sort(textures.begin(), textures.end());
    out.put<uint32_t>(static_cast<uint32_t>(textures.size()));
    for (const native::Id id : textures)
    {
        const State::Kept &kept = s.texels[id];
        out.put<uint32_t>(id);
        out.put<uint64_t>(s.textureKeys[id]);
        out.put<uint32_t>(kept.width);
        out.put<uint32_t>(kept.height);
        out.put<uint8_t>(kept.indexed ? 1u : 0u);
        out.put<uint32_t>(kept.palette);
        out.put<uint64_t>(static_cast<uint64_t>(kept.data->size()));
        out.bytes(kept.data->data(), kept.data->size());
    }
    const auto isSaved = [&](native::Id id) { return std::binary_search(textures.begin(), textures.end(), id); };
    const auto putTextureMap = [&](const std::unordered_map<uint32_t, std::pair<uint32_t, native::Id>> &map)
    {
        uint32_t n = 0;
        for (const auto &[tbp, at] : map)
            n += isSaved(at.second) ? 1u : 0u;
        out.put<uint32_t>(n);
        for (const auto &[tbp, at] : map)
            if (isSaved(at.second))
            {
                out.put<uint32_t>(tbp);
                out.put<uint32_t>(at.first);
                out.put<uint32_t>(at.second);
            }
    };
    putTextureMap(s.textureAt);
    putTextureMap(s.residentTexture);
    const auto putIdMap = [&](const std::unordered_map<uint32_t, native::Id> &map)
    {
        putMap(out, map, [&](uint32_t key, native::Id id) {
            out.put<uint32_t>(key);
            out.put<uint32_t>(id);
        });
    };
    putIdMap(s.paletteAt);
    putIdMap(s.residentPalette);
    putIdMap(s.targetAt);
    putIdMap(s.depthAt);

    out.put<uint32_t>(static_cast<uint32_t>(s.targets.size()));
    for (const auto &[base, target] : s.targets)
    {
        out.put<uint32_t>(base);
        out.put<native::Target>(target);
    }
    putMap(out, s.views, [&](uint32_t key, const native::Target &t) {
        out.put<uint32_t>(key);
        out.put<native::Target>(t);
    });
    putMap(out, s.viewWidths, [&](uint32_t base, const std::vector<uint32_t> &widths) {
        out.put<uint32_t>(base);
        out.put<uint32_t>(static_cast<uint32_t>(widths.size()));
        for (const uint32_t w : widths)
            out.put<uint32_t>(w);
    });
    putMap(out, s.depthRecords, [&](native::Id id, const native::Target &t) {
        out.put<uint32_t>(id);
        out.put<native::Target>(t);
    });

    out.put<uint32_t>(static_cast<uint32_t>(s.hostImages.size()));
    for (const auto &[key, image] : s.hostImages)
    {
        out.put<uint32_t>(key.first);
        out.put<uint32_t>(key.second);
        out.put<uint32_t>(image.dbw);
        out.put<uint32_t>(image.psm);
        out.put<uint32_t>(image.height);
        out.put<uint64_t>(image.seq);
        out.put<uint64_t>(image.version);
        out.put<uint64_t>(static_cast<uint64_t>(image.pixels.size()));
        out.bytes(image.pixels.data(), image.pixels.size());
    }
    const auto putSeq = [&](const std::unordered_map<uint32_t, uint64_t> &map)
    {
        putMap(out, map, [&](uint32_t key, uint64_t value) {
            out.put<uint32_t>(key);
            out.put<uint64_t>(value);
        });
    };
    putSeq(s.uploadedSeq);
    putSeq(s.drawnSeq);
    putSeq(s.takenSeq);
    putSeq(s.takenPaletteSeq);
}

void loadState(ps2_savestate::Reader &in)
{
    in.expectTag(kTagProducer);
    if (in.get<uint8_t>() == 0u)
        return;
    // Read whole into a table of its own first: a damaged section leaves the
    // running tables as they are.
    State fresh;
    fresh.nextTexture = in.get<uint32_t>();
    fresh.nextPalette = in.get<uint32_t>();
    fresh.nextTarget = in.get<uint32_t>();
    fresh.sceneBase = in.get<uint32_t>();
    fresh.sceneBaseKnown = in.get<uint8_t>() != 0u;
    fresh.layer = in.get<uint32_t>();
    fresh.layerWidth = in.get<uint16_t>();
    fresh.layerHeight = in.get<uint16_t>();
    fresh.sequence = in.get<uint64_t>();

    std::vector<native::Palette> palettes;
    for (uint32_t i = 0, n = getCount(in, 1u << 20); i < n; ++i)
    {
        const uint64_t key = in.get<uint64_t>();
        native::Palette record;
        record.id = in.get<uint32_t>();
        const uint32_t size = in.get<uint32_t>();
        if (size == 0u || size > 256u * 4u || (size & 3u) != 0u)
            throw ps2_savestate::SaveStateError("save state palette is damaged");
        auto colors = std::make_shared<std::vector<uint8_t>>(size);
        in.bytes(colors->data(), size);
        record.entries = static_cast<uint16_t>(size / 4u);
        fresh.paletteIds[key] = record.id;
        fresh.paletteColors[record.id] = colors;
        record.colors = std::move(colors);
        palettes.push_back(std::move(record));
    }

    std::vector<native::Texture> textures;
    for (uint32_t i = 0, n = getCount(in, 1u << 20); i < n; ++i)
    {
        native::Texture record;
        record.id = in.get<uint32_t>();
        const uint64_t key = in.get<uint64_t>();
        const uint32_t width = in.get<uint32_t>();
        const uint32_t height = in.get<uint32_t>();
        const bool indexed = in.get<uint8_t>() != 0u;
        record.palette = in.get<uint32_t>();
        const uint64_t size = in.get<uint64_t>();
        if (width == 0u || height == 0u || width > 4096u || height > 4096u || size > (256ull << 20))
            throw ps2_savestate::SaveStateError("save state texture is damaged");
        auto texels = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(size));
        in.bytes(texels->data(), texels->size());
        record.width = static_cast<uint16_t>(width);
        record.height = static_cast<uint16_t>(height);
        record.format = indexed ? native::PixelFormat::Index8 : native::PixelFormat::Rgba8;
        fresh.textureIds[key] = record.id;
        fresh.textureKeys[record.id] = key;
        fresh.texels[record.id] = {texels, width, height, indexed, record.palette};
        record.texels = std::move(texels);
        textures.push_back(std::move(record));
    }
    const auto getTextureMap = [&](std::unordered_map<uint32_t, std::pair<uint32_t, native::Id>> &map)
    {
        for (uint32_t i = 0, n = getCount(in, 1u << 20); i < n; ++i)
        {
            const uint32_t tbp = in.get<uint32_t>();
            const uint32_t psm = in.get<uint32_t>();
            map[tbp] = {psm, in.get<uint32_t>()};
        }
    };
    getTextureMap(fresh.textureAt);
    getTextureMap(fresh.residentTexture);
    const auto getIdMap = [&](std::unordered_map<uint32_t, native::Id> &map)
    {
        for (uint32_t i = 0, n = getCount(in, 1u << 20); i < n; ++i)
        {
            const uint32_t key = in.get<uint32_t>();
            map[key] = in.get<uint32_t>();
        }
    };
    getIdMap(fresh.paletteAt);
    getIdMap(fresh.residentPalette);
    getIdMap(fresh.targetAt);
    getIdMap(fresh.depthAt);

    for (uint32_t i = 0, n = getCount(in, 1u << 20); i < n; ++i)
    {
        const uint32_t base = in.get<uint32_t>();
        fresh.targets[base] = in.get<native::Target>();
    }
    for (uint32_t i = 0, n = getCount(in, 1u << 20); i < n; ++i)
    {
        const uint32_t key = in.get<uint32_t>();
        fresh.views[key] = in.get<native::Target>();
    }
    for (uint32_t i = 0, n = getCount(in, 1u << 20); i < n; ++i)
    {
        const uint32_t base = in.get<uint32_t>();
        std::vector<uint32_t> &widths = fresh.viewWidths[base];
        for (uint32_t j = 0, m = getCount(in, 4096u); j < m; ++j)
            widths.push_back(in.get<uint32_t>());
    }
    for (uint32_t i = 0, n = getCount(in, 1u << 20); i < n; ++i)
    {
        const uint32_t id = in.get<uint32_t>();
        fresh.depthRecords[id] = in.get<native::Target>();
    }

    for (uint32_t i = 0, n = getCount(in, 1u << 16); i < n; ++i)
    {
        const uint32_t base = in.get<uint32_t>();
        const uint32_t psm = in.get<uint32_t>();
        State::HostImage &image = fresh.hostImages[{base, psm}];
        image.dbw = in.get<uint32_t>();
        image.psm = in.get<uint32_t>();
        image.height = in.get<uint32_t>();
        image.seq = in.get<uint64_t>();
        image.version = in.get<uint64_t>();
        const uint64_t size = in.get<uint64_t>();
        if (size > (64ull << 20))
            throw ps2_savestate::SaveStateError("save state host image is damaged");
        image.pixels.resize(static_cast<size_t>(size));
        in.bytes(image.pixels.data(), image.pixels.size());
    }
    const auto getSeq = [&](std::unordered_map<uint32_t, uint64_t> &map)
    {
        for (uint32_t i = 0, n = getCount(in, 1u << 20); i < n; ++i)
        {
            const uint32_t key = in.get<uint32_t>();
            map[key] = in.get<uint64_t>();
        }
    };
    getSeq(fresh.uploadedSeq);
    getSeq(fresh.drawnSeq);
    getSeq(fresh.takenSeq);
    getSeq(fresh.takenPaletteSeq);

    if (!native::enabled())
        return;
    State &s = state();
    std::lock_guard lock(s.mutex);
    // What the producer keeps through a load: the cameras (the renderer
    // keeps them by id, and ids go on counting), the counters, the flags
    // that say which effects are on. Everything about the game's textures,
    // palettes and targets is the state's.
    s.nextTexture = fresh.nextTexture;
    s.nextPalette = fresh.nextPalette;
    s.nextTarget = fresh.nextTarget;
    s.sceneBase = fresh.sceneBase;
    s.sceneBaseKnown = fresh.sceneBaseKnown;
    s.layer = fresh.layer;
    s.layerWidth = fresh.layerWidth;
    s.layerHeight = fresh.layerHeight;
    s.sequence = fresh.sequence;
    s.textureIds = std::move(fresh.textureIds);
    s.paletteIds = std::move(fresh.paletteIds);
    s.textureKeys = std::move(fresh.textureKeys);
    s.textureAt = std::move(fresh.textureAt);
    s.paletteAt = std::move(fresh.paletteAt);
    s.targetAt = std::move(fresh.targetAt);
    s.targets = std::move(fresh.targets);
    s.depthAt = std::move(fresh.depthAt);
    s.depthRecords = std::move(fresh.depthRecords);
    s.residentTexture = std::move(fresh.residentTexture);
    s.residentPalette = std::move(fresh.residentPalette);
    s.views = std::move(fresh.views);
    s.viewWidths = std::move(fresh.viewWidths);
    s.hostImages = std::move(fresh.hostImages);
    s.uploadedSeq = std::move(fresh.uploadedSeq);
    s.drawnSeq = std::move(fresh.drawnSeq);
    s.takenSeq = std::move(fresh.takenSeq);
    s.takenPaletteSeq = std::move(fresh.takenPaletteSeq);
    s.texels = std::move(fresh.texels);
    s.paletteColors = std::move(fresh.paletteColors);
    s.keptTextures.clear();
    s.keptPalettes.clear();
    s.produced.clear();
    s.hostTextures.clear();
    s.hostPalettes.clear();
    s.copiedTo.clear();
    s.routing = false;
    s.lastCamera = 0u;

    // The renderer gets every record again, under the ids the draws will
    // name: palettes first, a texture names its own.
    for (native::Palette &record : palettes)
        native::push(std::move(record));
    for (native::Texture &record : textures)
        native::push(std::move(record));
    for (const auto &[base, target] : s.targets)
        native::push(native::Target(target));
    for (const auto &[key, target] : s.views)
        if (target.id != 0u)
            native::push(native::Target(target));
    for (const auto &[id, target] : s.depthRecords)
        native::push(native::Target(target));
    if (s.layer != 0u)
    {
        native::Target record;
        record.id = s.layer;
        record.role = native::TargetRole::Offscreen;
        record.width = s.layerWidth;
        record.height = s.layerHeight;
        native::push(std::move(record));
    }
}

// The contents of the render targets the game draws once and samples for a
// while (a cached shadow, a minimap): no other record holds them, and the game
// does not draw them again after a load, so the draws that sample them were
// dropped or sampled whatever the target held. Read back from the renderer at
// the game's pixel size; the small targets only (the big ones are the frame's
// own, drawn again at once).
void saveFills(ps2_savestate::Writer &out)
{
    constexpr uint32_t kMaxPixels = 512u * 512u;
    constexpr uint32_t kMaxTargets = 96u;
    struct Fill
    {
        native::Id id;
        uint32_t width, height;
        std::vector<uint8_t> rgba;
    };
    std::vector<Fill> fills;
    size_t asked = 0;
    if (native::enabled())
    {
        std::vector<native::Target> wanted;
        {
            State &s = state();
            std::lock_guard lock(s.mutex);
            const auto consider = [&](const native::Target &t)
            {
                if (t.id == 0u || t.id == kSceneTarget || t.id == s.layer || t.role != native::TargetRole::Offscreen ||
                    t.format != native::PixelFormat::Rgba8 || t.width == 0u || t.height == 0u ||
                    uint32_t(t.width) * t.height > kMaxPixels || wanted.size() >= kMaxTargets)
                    return;
                for (const native::Target &other : wanted)
                    if (other.id == t.id)
                        return;
                wanted.push_back(t);
            };
            for (const auto &[base, t] : s.targets)
                consider(t);
            for (const auto &[key, t] : s.views)
                consider(t);
        }
        asked = wanted.size();
        // All asked first: the presenting thread answers them together.
        std::vector<std::pair<native::Target, uint32_t>> reads;
        for (const native::Target &t : wanted)
        {
            native::ColorRead read;
            read.target = t.id;
            read.whole = true;
            reads.emplace_back(t, native::beginColorRead(read));
        }
        // The first read that is not answered in time (the presenter has
        // stopped, as when the game quits) ends the waiting: the rest are
        // taken as they are.
        uint32_t patience = 500u;
        for (const auto &[t, request] : reads)
        {
            Fill fill{t.id, 0u, 0u, {}};
            if (native::waitColorReadSized(request, fill.rgba, fill.width, fill.height, patience) &&
                fill.width != 0u && fill.height != 0u && fill.rgba.size() == size_t(fill.width) * fill.height * 4u)
                fills.push_back(std::move(fill));
            else
                patience = 0u;
        }
    }
    if (std::getenv("RG_STATE_LOG") != nullptr)
    {
        std::string ids;
        for (const Fill &f : fills)
            ids += " " + std::to_string(f.id) + "(" + std::to_string(f.width) + "x" + std::to_string(f.height) + ")";
        std::fprintf(stderr, "[savestate] render targets kept: %zu of %zu:%s\n", fills.size(), asked, ids.c_str());
    }
    out.tag(ps2_savestate::makeTag('T', 'G', 'F', '1'));
    out.put<uint32_t>(static_cast<uint32_t>(fills.size()));
    for (const Fill &f : fills)
    {
        out.put<uint32_t>(f.id);
        out.put<uint32_t>(f.width);
        out.put<uint32_t>(f.height);
        out.bytes(f.rgba.data(), f.rgba.size());
    }
}

// The uploads the game thread has made that the VIF1 thread has not taken
// yet (takeProduced): the game thread's tables run ahead of the stream, and a
// texture it uploaded a moment before the save is taken only when the stream
// reaches its transfer, after the load. Without them the stream's tables keep
// the texture that was there before (another format, often), and the draws
// that sample the new one find nothing (a grey floor under the battle's
// rewards).
void saveProduced(ps2_savestate::Writer &out)
{
    out.tag(ps2_savestate::makeTag('P', 'R', 'D', '1'));
    if (!native::enabled())
    {
        out.put<uint32_t>(0u);
        return;
    }
    State &s = state();
    std::lock_guard lock(s.mutex);
    std::vector<const State::Produced *> kept;
    for (const State::Produced &p : s.produced)
    {
        const bool held = p.palette ? s.paletteColors.count(p.id) != 0u
                                    : (s.textureKeys.count(p.id) != 0u && s.texels.count(p.id) != 0u &&
                                       s.texels[p.id].data != nullptr);
        if (held)
            kept.push_back(&p);
    }
    out.put<uint32_t>(static_cast<uint32_t>(kept.size()));
    for (const State::Produced *p : kept)
    {
        out.put<uint32_t>(p->dbp);
        out.put<uint32_t>(p->dbw);
        out.put<uint32_t>(p->dpsm);
        out.put<uint32_t>(p->width);
        out.put<uint32_t>(p->height);
        out.put<uint8_t>(p->palette ? 1u : 0u);
        out.put<uint32_t>(p->key);
        out.put<uint32_t>(p->psm);
        out.put<uint32_t>(p->id);
        out.put<uint64_t>(p->hash);
        out.put<uint32_t>(p->bytes);
    }
}

void loadProduced(ps2_savestate::Reader &in)
{
    in.expectTag(ps2_savestate::makeTag('P', 'R', 'D', '1'));
    std::deque<State::Produced> produced;
    for (uint32_t i = 0, n = getCount(in, 8192u); i < n; ++i)
    {
        State::Produced p;
        p.dbp = in.get<uint32_t>();
        p.dbw = in.get<uint32_t>();
        p.dpsm = in.get<uint32_t>();
        p.width = in.get<uint32_t>();
        p.height = in.get<uint32_t>();
        p.palette = in.get<uint8_t>() != 0u;
        p.key = in.get<uint32_t>();
        p.psm = in.get<uint32_t>();
        p.id = in.get<uint32_t>();
        p.hash = in.get<uint64_t>();
        p.bytes = in.get<uint32_t>();
        produced.push_back(p);
    }
    if (!native::enabled())
        return;
    State &s = state();
    std::lock_guard lock(s.mutex);
    s.produced = std::move(produced);
}

void loadFills(ps2_savestate::Reader &in)
{
    in.expectTag(ps2_savestate::makeTag('T', 'G', 'F', '1'));
    std::vector<native::TargetFill> fills;
    for (uint32_t i = 0, n = getCount(in, 1024u); i < n; ++i)
    {
        native::TargetFill fill;
        fill.id = in.get<uint32_t>();
        const uint32_t width = in.get<uint32_t>();
        const uint32_t height = in.get<uint32_t>();
        if (width == 0u || height == 0u || width > 4096u || height > 4096u)
            throw ps2_savestate::SaveStateError("save state target is damaged");
        auto rgba = std::make_shared<std::vector<uint8_t>>(size_t(width) * height * 4u);
        in.bytes(rgba->data(), rgba->size());
        // The read gave alpha as the game's (0x80 is 1.0); the target stores
        // it as 0xFF is 1.0.
        for (size_t at = 3; at < rgba->size(); at += 4)
            (*rgba)[at] = static_cast<uint8_t>(std::min<uint32_t>(255u, ((*rgba)[at] * 255u + 64u) / 128u));
        fill.width = static_cast<uint16_t>(width);
        fill.height = static_cast<uint16_t>(height);
        fill.rgba = std::move(rgba);
        fills.push_back(std::move(fill));
    }
    if (!native::enabled())
        return;
    for (native::TargetFill &fill : fills)
        native::push(std::move(fill));
}
} // namespace rg::nativeproducer

#else

namespace rg::nativeproducer
{
void texture(const TextureLevel &) {}
void palette(const uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t) {}
void target(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, int) {}
void noteWithheld(bool, uint32_t) {}
void notePassed(Passed) {}
void noteSplit() {}
bool popProduced(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, TakenProduced &) { return false; }
void applyProduced(const TakenProduced &) {}
bool takeProduced(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, bool &, uint64_t &, uint32_t &) { return false; }
void noteContinuedInPacket() {}
bool mesh(const GSNativeMesh &, const GSDrawState *, const uint8_t *, uint32_t) { return false; }
bool pipelineOn() { return false; }
uint64_t uploadHash(const uint8_t *, size_t) { return 0u; }
uint32_t captureTarget(uint32_t) { return 0u; }
bool readDepth(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, std::vector<uint8_t> &) { return false; }
void replaceUpload(bool, uint32_t, uint32_t, uint32_t, uint32_t, const uint8_t *, uint32_t) {}
void hostUpload(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const uint8_t *, uint32_t) {}
void noteEffect(const GSNativeEffect &) {}
bool piece(const GSNativeMesh &, const GSDrawState *, bool) { return false; }
bool effect(const GSNativeEffect &) { return false; }
void noteLocalCopy(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                   uint32_t, uint32_t) {}
uint32_t textureAt(uint32_t, uint32_t) { return 0u; }
uint32_t paletteAt(uint32_t) { return 0u; }
uint32_t targetAt(uint32_t) { return 0u; }
void saveState(ps2_savestate::Writer &out) { out.tag(ps2_savestate::makeTag('N', 'P', 'R', '1')); out.put<uint8_t>(0u); }
void loadState(ps2_savestate::Reader &in)
{
    in.expectTag(ps2_savestate::makeTag('N', 'P', 'R', '1'));
    in.get<uint8_t>();
}
void saveFills(ps2_savestate::Writer &out) { out.tag(ps2_savestate::makeTag('T', 'G', 'F', '1')); out.put<uint32_t>(0u); }
void loadFills(ps2_savestate::Reader &in)
{
    in.expectTag(ps2_savestate::makeTag('T', 'G', 'F', '1'));
    in.get<uint32_t>();
}
void saveProduced(ps2_savestate::Writer &out) { out.tag(ps2_savestate::makeTag('P', 'R', 'D', '1')); out.put<uint32_t>(0u); }
void loadProduced(ps2_savestate::Reader &in)
{
    in.expectTag(ps2_savestate::makeTag('P', 'R', 'D', '1'));
    in.get<uint32_t>();
}
} // namespace rg::nativeproducer

#endif
