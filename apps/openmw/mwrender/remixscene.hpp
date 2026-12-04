#ifndef OPENMW_MWRENDER_REMIXSCENE_H
#define OPENMW_MWRENDER_REMIXSCENE_H

#include <cstdint>
#include <filesystem>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <osg/Matrixf>
#include <osg/Node>
#include <osg/observer_ptr>
#include <osg/ref_ptr>

#include <components/remixrt/runtime.hpp>

namespace osg
{
    class Camera;
    class Drawable;
    class FrameStamp;
    class Geometry;
    class Image;
    class Texture2D;
}

namespace SceneUtil
{
    class LightSource;
    class MorphGeometry;
    class RigGeometry;
    class StateSetUpdater;
}

namespace osgParticle
{
    class ParticleSystem;
}

namespace NifOsg
{
    class UVController;
}

namespace MWRender
{
    /// Feeds OpenMW's scene graph to the Remix runtime, one frame at a time.
    ///
    /// Remix reconstructs a scene from meshes, materials, lights and a camera rather than intercepting
    /// draw calls, so something has to walk OSG and hand it over. That is this. It lives in mwrender
    /// rather than in components/remixrt because deciding *what* a subgraph is -- sky, terrain, actor,
    /// GUI -- is OpenMW policy, and VisMask is the thing that already knows.
    ///
    /// Design notes worth having before changing anything here:
    ///
    /// - **Units are OpenMW's, not metres.** The camera is submitted in OpenMW units, so geometry has to
    ///   match or the two desynchronise. One metre is about 70 units, which means Remix's distance-based
    ///   effects (volumetrics, fog, light falloff) are all being fed numbers ~70x larger than they would
    ///   see from a normal game. Converting is a real decision to make later; doing it to geometry alone
    ///   would be worse than not doing it at all.
    ///
    /// - **Meshes are cached by osg::Geometry pointer.** OpenMW shares geometry heavily between
    ///   instances -- ObjectPaging and Groundcover exist to do exactly that -- so converting per instance
    ///   would multiply the work by the instance count. The API has no mesh-update entry point, so a
    ///   changed mesh means destroy and recreate.
    ///
    /// - **The mesh hash IS the identity.** remixapi_MeshHandle is a reinterpret_cast of the hash the
    ///   caller supplies, so two live meshes sharing a hash silently alias. The hash is derived from the
    ///   geometry pointer, which is unique while it lives; entries are destroyed on eviction so a reused
    ///   address cannot inherit a stale mesh.
    class RemixScene
    {
    public:
        RemixScene(RemixRT::Runtime& runtime, const std::filesystem::path& userDataPath);
        ~RemixScene();

        RemixScene(const RemixScene&) = delete;
        RemixScene& operator=(const RemixScene&) = delete;

        /// Submits the camera and everything visible under \a sceneRoot for this frame.
        ///
        /// Call once per frame before Runtime::present, which is what actually renders what was
        /// submitted. Returns the number of instances handed over, which is the single most useful
        /// number when the frame comes out empty: zero means the traversal found nothing, and anything
        /// else moves the question downstream.
        /// @param frameStamp the viewer's, needed because the state set controllers evaluated during the
        ///        traversal read their time from the visitor's frame stamp -- an AutoPlay controller's source
        ///        is a SceneUtil::FrameTimeSource, which reads simulation time straight off it. Without one
        ///        those controllers cannot be evaluated at all, and using anything other than the viewer's
        ///        would run every animated effect on a clock of its own.
        unsigned int submit(osg::Node* sceneRoot, const osg::Camera& camera, osg::FrameStamp* frameStamp);

        /// Records a grass model against the mesh hash a replacement pack would bind to, and logs the pairing
        /// the first time each mesh is seen.
        ///
        /// One line per distinct grass model rather than per frame or per chunk: there are a few hundred
        /// groundcover models installed and only the handful in the current region are ever submitted, so this
        /// amounts to a short list of exactly what a region's grass consists of.
        /// @param extent the blade's own width, depth and height in game units, before any per-copy scale.
        ///        Reported because a replacement asset has to be scaled to match it, and guessing that factor
        ///        costs a build and a play session per attempt where measuring costs neither.
        /// @param base the blade's lowest vertex on Z, which is the height a replacement's own pivot has to
        ///        agree with or it floats or sinks by the difference.
        void noteGroundcoverModel(unsigned long long mesh, const std::string& model, unsigned int copies,
            const float (&extent)[3], float base);

        /// A state set for \a updater to write its animated attributes into.
        ///
        /// Public because the submission traversal is what discovers these, and it is a separate class.
        ///
        /// Seeded with setDefaults on first use, which is not optional: the controllers mutate the attributes
        /// setDefaults installs rather than adding their own, and UVController::apply static_casts the TexMat
        /// straight out of the state set and calls setMatrix on it. An unseeded state set is a null
        /// dereference, not a missing animation.
        osg::StateSet& animatedStateFor(SceneUtil::StateSetUpdater& updater);
        /// Assembles a NIF texture flipbook's frames into one 1 x N sprite sheet, or null if it cannot.
        ///
        /// Block-copies compressed frames rather than decoding them: BC1, BC2 and BC3 store each 4x4 texel
        /// block independently, so frames placed on 4-texel boundaries can be concatenated losslessly.
        /// Uncompressed RGBA is row-copied. Cached on the first frame's image, so a sheet shared by many
        /// meshes is built once, and a refusal is cached too so the same frames are not retried every frame.
        ///
        /// Refuses rather than guesses: frames must agree on size and format, compressed frames must be a
        /// multiple of four in both axes, and the atlas must stay within 8192 texels across.
        const osg::Image* spriteSheetFor(const std::vector<osg::ref_ptr<osg::Texture2D>>& frames);

        /// Instances submitted on the last call to submit().
        unsigned int lastInstanceCount() const { return mLastInstanceCount; }

        /// Whether the mesh the last submitGeometry() returned needs bone transforms per instance.
        bool lastMeshIsSkinned() const { return mLastMeshBonesPerVertex > 0; }

        /// Lights submitted on the last call to submit().
        unsigned int lastLightCount() const { return mLastLightCount; }

        /// Meshes currently held in the cache.
        unsigned int cachedMeshCount() const { return static_cast<unsigned int>(mMeshes.size()); }

        /// Describes the surface appearance a drawable inherits from the OSG state above it.
        ///
        /// Assembled by the traversal, because texture and alpha state in OSG live on state sets
        /// anywhere up the path, not on the drawable.
        struct SurfaceState
        {
            /// Albedo texture, or null for the untextured fallback material. Const because it is read
            /// out of state sets reached through const traversal; nothing here modifies the scene.
            const osg::Texture2D* mTexture = nullptr;
            /// Specular map, when the mesh provides one.
            ///
            /// OpenMW stores a Blinn-Phong exponent in the alpha channel (objects.frag: shininess =
            /// specTex.a * 255) and a specular tint in RGB. Only the exponent has anywhere to go in Remix,
            /// which describes a surface by roughness rather than by a specular lobe. See
            /// roughnessTextureFor for the conversion and why the tint is dropped.
            const osg::Texture2D* mSpecularMap = nullptr;
            /// Glow map, when the mesh provides one.
            ///
            /// Morrowind's own way of saying "this part of the surface emits light": a NiTexturingProperty
            /// glow slot, which OpenMW binds and tags as emissiveMap. It is not a filename convention like
            /// the normal and specular maps, so it needs no pack to exist -- vanilla meshes carry these on
            /// lanterns, runes, glowing plants and enchanted items. Uploaded as colour rather than data,
            /// because it names an emitted colour and not a scalar.
            const osg::Texture2D* mEmissiveMap = nullptr;

            /// Dark and detail stages, and the units they are bound to.
            ///
            /// Neither has a slot in a Remix material, and until now both were dropped. That is not a
            /// rounding error on Morrowind's assets: OpenMW's rasteriser multiplies a dark map into the
            /// base (objects.frag L156) and a detail map into it at twice strength (L176), and the Glow in
            /// the Dahrk night windows put the entire window lattice on the detail stage. Dropping it is
            /// why those panes render as a bare gradient.
            ///
            /// Kept here so RemixStageBake::combine can fold them into one albedo. The *unit* is recorded
            /// alongside each because that is what identifies the stage's texcoords: OSG gives every
            /// texture unit its own texcoord array, and nifloader binds the array for whichever uvSet the
            /// stage named. The affine relating a stage's coords to the base's is solved from those arrays
            /// rather than assumed, because assuming it is exactly how an earlier attempt produced a
            /// lattice that was flipped and magnified -- these scales are routinely negative and in the
            /// tens.
            const osg::Texture2D* mDarkMap = nullptr;
            const osg::Texture2D* mDetailMap = nullptr;
            /// ~0u when the corresponding stage is absent, or when the unit could not be determined.
            unsigned int mDiffuseUnit = ~0u;
            unsigned int mDarkUnit = ~0u;
            unsigned int mDetailUnit = ~0u;

            /// Which texture units mTexMat actually drives, as a bitmask indexed by unit.
            ///
            /// This is what decides whether an animated base transform can be left live instead of being
            /// frozen into the bake. NifOsg's UVController allocates one osg::TexMat and assigns that same
            /// object to every unit reading the uv set it animates -- controller.cpp says so where it only
            /// bothers to set the matrix once, "because all other texture units share the same TexMat". So
            /// membership is a pointer comparison against unit 0's matrix, and it is exact.
            ///
            /// When every stage's unit is in this set, the matrix is a common factor of the whole product:
            /// base(Mt) * detail(Mt) is f(Mt), so f is baked once and the matrix left on the surface, and an
            /// animated one keeps animating. When some stage's unit is not, no such factorisation exists and
            /// the matrix has to go inside the bake, which freezes it.
            ///
            /// A bitmask rather than a flag per stage because of *when* it can be known. The animated matrix
            /// does not live on the drawable's own state set at all -- a StateSetUpdater on an AnimFlag_AutoPlay
            /// node is a cull callback, so the traversal evaluates it into a separate state set and merges that
            /// at node push time, before the drawable's textures have been seen. A verdict computed per stage
            /// while merging the drawable's state set is therefore computed from the one state set that carries
            /// no matrices, where every unit compares equal to every other. That is exactly what made the
            /// logs-on-fire dark map scroll: it read uv set 1 while the controller animated uv set 0, and the
            /// host concluded it moved with the base. Units are just indices, so they can be recorded whenever
            /// the matrix is seen and resolved against the stage units later.
            unsigned int mTexMatUnits = 0;

            /// Alpha-test threshold, 0..255. Zero means no cutout, i.e. fully opaque.
            unsigned char mAlphaTestReference = 0;
            /// Whether the surface is alpha blended.
            ///
            /// Tracked separately from the threshold because most of Morrowind's foliage asks for
            /// blending and no test at all, and a path tracer has to be told to make a cutout out of it
            /// -- see materialFor. Without this, alpha-blended leaves come through as solid polygons.
            bool mAlphaBlend = false;
            /// Whether the surface blends ADDITIVELY, i.e. its blend function has a destination factor of
            /// GL_ONE and so can only ever brighten what is behind it.
            ///
            /// This is the difference between a flame and a smoke plume, and it cannot be inferred from
            /// mAlphaBlend -- both are blended, and Morrowind uses the same particle machinery for both. An
            /// additive surface is emissive by construction; an alpha-blended one occludes and must be lit.
            bool mAdditive = false;
            /// Luminance of the material's emissive colour; 0 when the mesh declares none.
            ///
            /// Morrowind's NiMaterialProperty carries an emissive colour that the fixed-function pipeline
            /// adds regardless of scene lighting, which is why smoke and steam look bright in raster despite
            /// being ordinary alpha-blended quads that occlude. mAdditive cannot stand in for it: both kinds
            /// are blended, and that test catches only the accumulating ones.
            ///
            /// A single scalar because that is all the runtime's emissiveIntensity accepts. Where a
            /// NiVertexColorProperty asks for emissive vertex colours, nifloader sets emission to white and
            /// the per-particle tint arrives in the vertex colours instead.
            /// Magnitude of the material's emissive colour: max(r, g, b), 0 when none is declared.
            ///
            /// Max component rather than luminance, to match how the runtime itself splits emission into a
            /// scale and a unit colour (see gbuffer_memory_polymorphic_surface_material_interaction.slangh:
            /// emissiveIntensity = max(r,g,b), emissiveColor = emissiveRadiance / emissiveIntensity). Using
            /// luma here and that split there would disagree, and the colour would come out wrong for
            /// anything not grey.
            ///
            /// Morrowind's NiMaterialProperty carries an emissive colour that the fixed-function pipeline
            /// adds regardless of scene lighting, which is why smoke and steam look bright in raster despite
            /// being ordinary alpha-blended quads that occlude. mAdditive cannot stand in for it: both kinds
            /// are blended, and that test catches only the accumulating ones.
            ///
            /// Where a NiVertexColorProperty asks for emissive vertex colours, nifloader sets emission to
            /// white and the per-particle tint arrives in the vertex colours instead.
            float mMaterialEmissive = 0.0f;
            /// The material's emissive colour, linear RGB, unnormalised. Zero when none is declared.
            ///
            /// Kept beside the magnitude rather than folded into it because a scalar cannot express hue: a
            /// green rune and a blue glow both reduce to one number, and both then render white. Split into
            /// intensity and unit colour at submission, matching the runtime's own convention.
            float mEmissiveColor[3] = { 0.0f, 0.0f, 0.0f };
            /// The material's diffuse colour, linear RGB. White when the mesh declares none.
            ///
            /// NiMaterialProperty's mDiffuse, a per-material tint that multiplies the albedo texture. Every
            /// tinted object rendered untinted before this was read.
            ///
            /// White is the correct default and is also what nifloader writes when a NiVertexColorProperty
            /// routes vertex colours into diffuse (colour mode AMBIENT_AND_DIFFUSE), so the two paths do not
            /// double-apply: in that case the tint travels in the vertex colours instead.
            float mDiffuseColor[3] = { 1.0f, 1.0f, 1.0f };
            /// The material's own opacity, 0..1, independent of any texture alpha.
            ///
            /// NiMaterialProperty's mAlpha, which nifloader stores in the w of the diffuse vector. Multiplies
            /// whatever the texture's alpha channel supplies.
            float mMaterialAlpha = 1.0f;
            /// Texture addressing for the albedo, as MDL enumerants: 0 Clamp, 1 Repeat.
            ///
            /// Repeat unless OpenMW explicitly clamps. The runtime defaults these to Repeat already and the
            /// comment on applyDefaultSamplerState explains why a wrong Clamp is worth avoiding -- it smears
            /// the last row and column of texels across everything past the edge, which reads as streaks
            /// locked to the surface. So Clamp is only ever emitted when the asset asks for it.
            unsigned char mWrapU = 1;
            unsigned char mWrapV = 1;
            /// An albedo supplied directly as an image, bypassing mTexture.
            ///
            /// Exists for composited terrain, whose real albedo is a render target with no image behind it
            /// -- so it is read back to the CPU and handed over this way. Takes precedence over mTexture
            /// when set, because for those chunks mTexture is the render target and unusable.
            /// Held by reference, not by pointer. This is a terrain chunk's readback image, produced on the
            /// draw thread and released when its chunk goes away, and it is captured here well before the
            /// upload that reads its pixels -- so a bare pointer only survives while the timing happens to
            /// be kind.
            osg::ref_ptr<const osg::Image> mExplicitImage;

            /// Per-vertex coverage for one terrain layer, taken from OpenMW's blend map and written into
            /// the vertex alpha.
            ///
            /// This is how a terrain layer's coverage reaches a path tracer at all. OpenMW draws each layer
            /// with the layer's diffuse tiled many times across the chunk and a blend map stretched once
            /// over it, and multiplies the two in a shader -- two textures at different frequencies, which
            /// a Remix surface with a single albedo cannot express. Sampling the blend map per vertex loses
            /// very little, because Morrowind's blend maps are already at roughly the terrain vertex
            /// density, and it needs no second texture and no bake.
            ///
            /// The consequence worth knowing is that the same chunk geometry submitted with different
            /// coverage produces a different vertex buffer and therefore a different mesh -- one per layer
            /// rather than one per chunk. That is also what a D3D9 game doing multi-pass terrain hands the
            /// runtime, so it is the cost the runtime is built for rather than a surprise.
            const osg::Image* mCoverageImage = nullptr;
            /// Blend map texture matrix, applied to the raw texcoord before sampling mCoverageImage.
            /// Separate from mTexMat because that one carries the *diffuse* tiling; the two differ by
            /// exactly the frequency this whole mechanism exists to reconcile.
            bool mHasCoverageTexMat = false;
            float mCoverageTexMat[6] = { 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f };
            /// Which layer of its chunk this is, so two layers sharing a geometry address do not collide
            /// in the mesh memo. Zero for everything that is not a terrain layer.
            unsigned int mCoverageLayer = 0;

            /// Whether this surface wants real order-independent transparency instead of the cutout that
            /// materialFor otherwise substitutes for alpha blending.
            ///
            /// The substitution is right for foliage and wrong for particles, and nothing about the state
            /// set distinguishes the two -- both arrive as "blend on, no alpha test". So the caller that
            /// knows which it is has to say so, which in practice means the particle path sets this.
            bool mPreferBlend = false;
            /// The 2D affine part of unit 0's texture matrix, as
            /// { m00, m01, m10, m11, m30, m31 }, applied to texcoords as a row vector.
            ///
            /// Has to be carried because Remix vertices have no UV transform: the only place a texture
            /// matrix can go is baked into the texcoords. Ignoring it is not cosmetic -- OpenMW scales
            /// terrain UVs this way to tile a layer across a chunk, so without it the base texture is
            /// stretched once over the whole chunk and reads as flat, featureless ground.
            float mTexMat[6] = { 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f };
            /// Whether mTexMat differs from identity, so the common case costs one bool rather than six
            /// float comparisons per drawable per frame.
            bool mHasTexMat = false;
            /// Whether a controller is driving this surface's texture coordinates at all, whatever the
            /// matrix currently reads.
            ///
            /// Deliberately not mHasTexMat, and the difference is the whole reason this exists. That one
            /// tests the live matrix against identity, which a scrolling matrix passes through every time
            /// its offset wraps; anything that changed a *material* on the strength of it would flip the
            /// material for one frame each cycle and leave two entries in the cache for one asset. This
            /// records the presence of the attribute, which is fixed for the life of the asset.
            ///
            /// Read by materialFor as the one signal separating a soft effect plane from foliage: both
            /// arrive as "blend on, no alpha test", but Morrowind animates the texcoords of smoke, steam
            /// and waterfalls and does not animate a leaf.
            bool mUvAnimated = false;
            /// Water gets a refractive material rather than whatever texture it happens to carry.
            bool mIsWater = false;
            /// Tangent-space normal map, when one is bound. Found by reading each texture unit's
            /// SceneUtil::TextureType tag rather than by assuming a unit index, because the ShaderVisitor
            /// picks the unit dynamically from however many the state set already had.
            const osg::Texture2D* mNormalMap = nullptr;
            /// Whether mNormalMap carries height in its alpha channel.
            ///
            /// True when OpenMW tagged the texture "normalHeightMap" rather than "normalMap". The two are
            /// the same image as far as the normal is concerned; only the tag says whether the alpha means
            /// anything. Recorded because the tag is gone by the time the material is built, and guessing
            /// from the presence of an alpha channel would treat every RGBA normal map as a height field.
            bool mHasNormalHeight = false;
            /// Frame count of the sprite sheet in mExplicitImage, or 0 when this surface has none.
            ///
            /// Doubles as the atlas column count: the sheet is laid out 1 x N, so the frame count and the
            /// column count are the same number. See spriteSheetFor for why a single row.
            unsigned char mSpriteSheetCols = 0;
            /// Sprite sheet playback rate in frames per second, 0 when this surface has no sheet.
            ///
            /// Non-zero is what tells the runtime the material is animated at all
            /// (rtx_instance_manager.cpp: m_isAnimated = surface.spriteSheetFPS != 0).
            unsigned char mSpriteSheetFps = 0;

            /// The UV animation driving this surface, or null when it has none.
            ///
            /// Held as well as its current matrix because a matrix is one frame and the stage bake needs the
            /// whole loop. Where a mesh's stages do not all move together the bake cannot leave the matrix
            /// live, so it evaluates this controller at evenly spaced phases, bakes one image per phase and
            /// hands the runtime a sprite sheet -- which is the difference between a frozen animation and a
            /// correct one on the 333 shapes in the installed set that need it.
            ///
            /// Not owned. The controller belongs to the node's callback, which outlives the traversal, and it
            /// is deliberately not part of the material key: two surfaces differing only by which controller
            /// animates them still bake to the same phases.
            const NifOsg::UVController* mUvController = nullptr;
        };

        /// Converts and caches one drawable, returning its Remix mesh handle, or 0 if unusable.
        /// Public only because the traversal visitor lives in the .cpp and calls back into here.
        ///
        /// @param rig when non-null, \a geometry is that rig's bind pose and the mesh is created with
        ///        skinning data derived from the rig's influences.
        unsigned long long submitGeometry(osg::Geometry& geometry, const SurfaceState& surface,
            const SceneUtil::RigGeometry* rig = nullptr);

        /// Queues one instance. Companion to submitGeometry, same reason for being public.
        ///
        /// Genuinely queues, rather than handing over immediately: the instance is held until the
        /// traversal finishes so that the triangle budget can admit nearest-first. See
        /// flushSubmissions for why that matters.
        ///
        /// @param rig when non-null, its current bone matrices are submitted with the instance. Must be
        ///        the same rig the mesh was created from. Read at flush time, still within this frame.
        /// @param pickingValue identifies this draw so the developer menu can resolve a click in the
        ///        scene to it. Must be distinct per draw within a frame; zero leaves it unpickable.
        /// @param distanceSquared world-space distance from the eye to this instance's bounding-sphere
        ///        centre, squared. The budget's sort key. Must be the *bound* centre and not the
        ///        transform's translation: ObjectPaging flattens static transforms into the vertices of
        ///        a merged chunk, so the translation of the largest instances in the scene says nothing
        ///        about where their geometry actually is.
        void drawSubmitted(unsigned long long mesh, const float* transform, unsigned int categoryFlags,
            bool doubleSided, const SceneUtil::RigGeometry* rig = nullptr,
            unsigned int pickingValue = 0, float distanceSquared = 0.0f);

        /// Records a submitted instance's world-space origin, for the diagnostic extent log.
        void noteInstancePosition(double x, double y, double z);

        /// Marks \a drawable's mesh as still part of the loaded scene without submitting it, for a
        /// drawable the traversal reached and then rejected.
        ///
        /// Culling is a visibility decision taken every frame; eviction is a residency decision about
        /// whether content still exists. Those were the same signal -- mesh lifetime was driven by
        /// "submitted recently" -- so anything the frustum rejected stopped being touched, fell due
        /// kMeshEvictionFrames later and had its acceleration structure destroyed. Turning back rebuilt
        /// it. At half a second of eviction window that is a BLAS rebuild for most of the world every
        /// time the player spins round, and a smaller one every few steps as objects cross the
        /// apparent-size threshold.
        ///
        /// Being reached by the traversal at all is the residency signal wanted here: the drawable is in
        /// the scene graph, so its cell is loaded. Content that genuinely goes away -- an unloaded cell,
        /// or an animated mesh superseded by the next pose -- stops being traversed, is never retained,
        /// and still evicts on the same schedule as before.
        ///
        /// Public for the same reason as submitGeometry: the traversal lives in the .cpp.
        void retainCulledDrawable(osg::Drawable& drawable);

        /// retainCulledDrawable for a caller that has already resolved the geometry.
        void retainGeometry(osg::Geometry& geometry);

        /// Submits one OpenMW light source, at the world position \a x, \a y, \a z.
        ///
        /// Public for the same reason as submitGeometry: the traversal lives in the .cpp.
        void submitLight(const SceneUtil::LightSource& source, double x, double y, double z);

        /// Turns one particle system into camera-facing quads and submits them.
        ///
        /// Separate from submitGeometry because a particle system has no geometry to cache: osgParticle
        /// builds its quads during drawing and they differ every frame, so the mesh is rebuilt rather
        /// than reused.
        ///
        /// @param localToWorld the accumulated transform at the drawable, applied only when the system's
        ///        particles are in local coordinates. Some are already in world space.
        /// @param cameraRight world-space camera right, for orienting the quads.
        /// @param cameraUp world-space camera up.
        void submitParticles(const osgParticle::ParticleSystem& particles, const SurfaceState& surface,
            const osg::Matrixd& localToWorld, const osg::Vec3f& cameraRight, const osg::Vec3f& cameraUp,
            unsigned int categoryFlags);

        /// Re-sends the camera from the last submit, without submitting any geometry.
        ///
        /// For the loops that drive the viewer themselves -- loading screens, the modal message box, video
        /// playback. They present a frame but submit no scene, and a frame with no camera is one Remix does
        /// not raytrace: it never reaches injectRTX, and the screen-overlay composite lives at the end of
        /// that path, after tone mapping. So the interface those loops draw was composited by nothing. It
        /// showed as a frozen picture during cell loads and a black screen during the intro videos, which
        /// are the same fault seen with and without a previous frame to leave on screen.
        ///
        /// Only the camera. Submitting geometry here would mean walking a scene graph that a cell load is
        /// in the middle of rebuilding, to draw a world that is deliberately not being shown. An empty
        /// scene path-traces to black, which is the right backdrop for a loading screen and for a video.
        ///
        /// False when no camera has been submitted yet and none could be synthesised.
        bool resubmitCamera();

    private:
        /// Submits a self-lit quad a fixed distance in front of the camera.
        ///
        /// Bisects the two ways "instances submitted, nothing on screen" can happen. This quad shares the
        /// mesh, material and instance path with real geometry but takes its transform straight from the
        /// camera basis, so it cannot be in the wrong place. Visible means the path works and the world
        /// transforms are wrong; invisible means the path itself is, and the world transforms are not
        /// worth looking at yet.
        void submitProbeQuad(const double* eye, const double* forward, const double* up,
            const double* right);

        /// Builds the probe quad's mesh and emissive material. Called once, on first use.
        void ensureProbeAssets();
        struct CachedMesh
        {
            unsigned long long mHandle = 0;
            /// Frame this mesh was last submitted on, so unused ones can be released. Without this the
            /// cache would grow without bound as the player moves and terrain repages.
            std::uint64_t mLastUsedFrame = 0;
            unsigned int mVertexCount = 0;
            unsigned int mIndexCount = 0;
            /// Baked into the mesh's surface at creation time, so a drawable whose material changes
            /// needs the mesh rebuilt -- the API has no way to retarget an existing one.
            unsigned long long mMaterial = 0;
            /// The texture matrix the cached texcoords were built with. Baked in for the same reason as
            /// the material: it lives in the vertex data, so a change means a rebuild.
            float mTexMat[6] = { 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f };
            /// The vertex array's modified count when this mesh was built.
            ///
            /// A vertex count comparison catches different geometry reusing an address, but not the same
            /// geometry whose contents changed underneath us -- which is exactly what morph animation is.
            /// OSG bumps this counter on every dirty(), and MorphGeometry::cull dirties the array on the
            /// frames it recomputes, so comparing it rebuilds precisely when the pose moved and never
            /// otherwise. Static geometry never touches it, and skinned meshes are keyed on their bind
            /// pose, so neither pays anything for this.
            unsigned int mModifiedCount = 0;
            /// Non-zero when the mesh was created with skinning, in which case instances of it have to
            /// supply bone transforms. Zero for static geometry, and also for a skin the runtime or this
            /// code refused, so it answers "does this instance need bones" rather than "is this a rig".
            unsigned int mBonesPerVertex = 0;
        };

        /// What a given osg::Geometry resolved to the last time it was submitted.
        ///
        /// Meshes are identified to Remix by a hash of their content, which is what makes the identity
        /// stable across runs and lets identical geometry share one mesh. Content hashing is too expensive
        /// to repeat for every drawable every frame, though, so the answer is memoised against the
        /// geometry's address and revalidated with the same cheap checks the mesh cache itself used to
        /// make: vertex count, OSG's modified counter, and the material and texture matrix that are baked
        /// into the mesh at creation.
        ///
        /// Separate from CachedMesh because the two are no longer one-to-one: several geometries can now
        /// resolve to the same mesh, which is the point.
        struct GeometryIdentity
        {
            unsigned long long mMeshHash = 0;
            /// Frame the geometry this memo describes was last known to be part of the loaded scene --
            /// which is not the same question as whether it was drawn. See retainGeometry.
            std::uint64_t mLastUsedFrame = 0;
            unsigned int mVertexCount = 0;
            unsigned int mModifiedCount = 0;
            unsigned long long mMaterial = 0;
            float mTexMat[6] = { 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f };
            /// Which layer of its terrain chunk this identity describes; zero for everything that is not
            /// a terrain layer. Held in the value rather than folded into the map key so that a lookup by
            /// geometry address alone reaches every layer -- see mGeometryIdentities.
            unsigned int mCoverageLayer = 0;
        };

        struct CachedTexture
        {
            unsigned long long mHash = 0;
            /// Zero means the image was examined and found unusable -- an unsupported pixel format, or
            /// data already released. Cached as a negative result so the conversion is not retried for
            /// every drawable sharing it, every frame.
            bool mUsable = false;
            /// The uploaded format, as a literal, for the diagnostic in materialFor. Worth keeping
            /// because a cutout against a format with no alpha channel -- BC1_RGB, or an RGB source
            /// widened with alpha forced to 255 -- is silently a no-op, and that looks exactly like the
            /// cutout never having been requested.
            const char* mFormat = "none";
            /// Frame this texture was last resolved for a drawable. Drives eviction: without it the cache
            /// only ever grew, because destroyTexture was reachable solely from shutdown. Every other
            /// cache in this class already carries the same stamp.
            std::uint64_t mLastUsedFrame = 0;
            /// The image this entry was built from, observed rather than held.
            ///
            /// Observed, so caching an image here does not keep it alive -- the point is to learn when
            /// OpenMW frees it, which is the only trustworthy signal that this entry is garbage. An idle
            /// timer cannot answer that question: a texture can go hundreds of frames without being
            /// resolved and still belong to a cell the player is standing in.
            ///
            /// It also repairs a correctness hole. The map key is the image's address, and addresses are
            /// reused once OpenMW frees an image, so a later image landing on a freed one's address used to
            /// resolve to the *previous* image's texture. Comparing the observer against the image in hand
            /// detects that. Nothing noticed before only because nothing was ever released.
            osg::observer_ptr<const osg::Image> mImage;
            /// Bytes handed to createTexture, so a release can subtract what an upload added. Zero for a
            /// negative result and for an entry that shares another's identity.
            std::size_t mBytes = 0;
        };

        /// Whether identities are computed the way Remix's D3D9 path would, so that a replacement pack
        /// authored against a Morrowind capture binds to geometry submitted here.
        ///
        /// This is the whole emulation, not one piece of it: mesh identity reproduces Remix's D3D9 geometry
        /// hash XORed with the albedo texture hash, and texture identity reproduces Remix's D3D9 texture
        /// hash so that a pack's mat_ overrides attach. OPENMW_REMIX_PACK_MATCH=0 turns both off together
        /// and replaces them with identities that are merely stable and distinct, which nothing authored
        /// against a Morrowind capture can match.
        ///
        /// Everything else is untouched. Remix still renders, replacement assets are still loaded and still
        /// able to bind, and the mod layer is still consulted -- what changes is only which identity a
        /// surface is offered under. That distinction matters because it makes this the mode an offline
        /// converter targets: a pack re-keyed to the identities this produces binds with the emulation off,
        /// and the emulation can then be deleted rather than merely disabled.
        bool mPackMatching = true;

        /// Ceiling on texture destroys in one frame.
        ///
        /// Textures and their materials were never released during play, so a session accumulated every
        /// texture it had ever seen. That was survivable while little was replaced; once mesh replacements
        /// bound and the active grid stopped batching, each cell load pulled in far more distinct materials
        /// and their high-resolution replacement textures, and video memory ran out -- a long stall, then
        /// VK_ERROR_DEVICE_LOST. Terrain made it worse still: with composite readback on, every terrain
        /// chunk contributes one uncompressed RGBA8 composite, and a session measured 338 of them.
        ///
        /// A cell boundary orphans a whole cell's textures on one frame, and a texture destroy releases far
        /// more memory than a mesh destroy, so the herd-arrival argument that budgets evictStaleMeshes
        /// applies here with more force.
        static constexpr unsigned int kTextureDestroysPerFrame = 32;

        /// Frames an unclaimed identity is left alone before it is destroyed. See mOrphanedSince.
        ///
        /// Long enough that a surface which reappears shortly after vanishing -- a menu reopened, a cell
        /// stepped back into -- re-claims its identity instead of being destroyed and rebuilt, and far longer
        /// than the runtime can still be holding a queued destroy for the handle.
        static constexpr std::uint64_t kTextureGraceFrames = 120;

        /// Releases textures whose source image OpenMW has freed, and the materials naming them.
        ///
        /// Deliberately not an idle timer. An earlier attempt released textures unused for a fixed number
        /// of frames, which destroyed textures out from under materials still drawing with them and turned
        /// surfaces permanently white -- permanently, because the identity is the content hash, so the
        /// re-upload is suppressed by the runtime's tombstone set, and because the dedupe record was never
        /// cleared so no re-upload was even attempted. Liveness here is a fact taken from OpenMW's own
        /// resource lifetime rather than inferred from a clock.
        ///
        /// Order is enforced by counting. A content hash can be named by several images, so a texture is
        /// destroyed only once the last image naming it is gone, and the materials referencing that hash --
        /// through either their albedo or their normal slot -- are destroyed first, because a material
        /// outliving its texture refers to nothing.
        void releaseOrphanedTextures();

        /// Gives up one cache entry's claim on its uploaded identity, without destroying anything.
        ///
        /// Separate from the destroy on purpose. Dropping the claim is safe at any point in a frame;
        /// destroying is not, because re-creating a hash the runtime still has queued for destruction is
        /// suppressed rather than honoured. So claims are released as soon as they are known to be dead and
        /// the destroy is left to the end-of-frame sweep, which also gives a re-claim within the same frame
        /// the chance to make the destroy unnecessary.
        void releaseTextureClaim(const CachedTexture& cached);

        struct CachedLight
        {
            unsigned long long mHandle = 0;
            std::uint64_t mLastUsedFrame = 0;
            /// Position and radiance the handle was created with. Remix has no light-update entry point,
            /// so a light that moves or changes colour has to be destroyed and recreated -- and OpenMW's
            /// lights do both constantly, since they are carried by actors and many of them flicker.
            /// Recreating unconditionally every frame would churn hundreds of handles a frame, so the
            /// values are kept here and compared.
            float mPosition[3] = { 0.0f, 0.0f, 0.0f };
            float mRadiance[3] = { 0.0f, 0.0f, 0.0f };
            float mRadius = 0.0f;
            /// The identity the handle was created under.
            ///
            /// Kept because the hash is derived from position and radius, so it survives a colour change
            /// but not a move. Recreating with an unchanged hash is the runtime's update path and must not
            /// be preceded by a destroy; a changed hash is a different light and the old handle has to be
            /// destroyed or it is never swept, since the cache entry it was reachable through is gone.
            /// Recomputing it instead of storing it would not do: the stored value is quantised by the
            /// move epsilon, and recomputing from a position that drifted below that threshold would
            /// silently change identity every frame.
            unsigned long long mHash = 0;
        };

        /// Releases lights not submitted this frame.
        void releaseStaleLights();

        /// Picks up live edits to the light emitter radius and intensity factor from Remix's developer
        /// menu, so lighting can be tuned while looking at it instead of over a restart.
        ///
        /// A poll rather than a callback because the values cross a process-internal boundary as strings
        /// in Remix's game-state store; there is no notification channel coming back the other way.
        void pollLightTuning();

        /// Releases particle meshes whose system was not submitted this frame.
        void releaseStaleParticleMeshes();

        /// Drops animated state sets whose updater was not visited this frame.
        ///
        /// Keyed by a raw updater pointer, so an entry outlives the node it came from. Cells change
        /// constantly, and without this the map would accumulate one entry per animated effect ever seen.
        void pruneAnimatedStates();

        /// One animated effect's evaluated state, kept across frames so setDefaults runs once.
        struct AnimatedState
        {
            osg::ref_ptr<osg::StateSet> mStateSet;
            std::uint64_t mLastUsedFrame = 0;
        };
        std::unordered_map<const void*, AnimatedState> mAnimatedStates;
        /// Grass mesh hashes already reported, so the pairing is logged once per model rather than per frame.
        std::unordered_set<unsigned long long> mLoggedGroundcoverModels;

        /// One particle system's mesh, rebuilt every frame it is visible.
        struct ParticleMesh
        {
            unsigned long long mHandle = 0;
            unsigned long long mMaterial = 0;
            std::uint64_t mLastUsedFrame = 0;
        };
        /// Keyed by particle system address. Unlike mMeshes this is never a cache hit -- the contents
        /// change every frame -- so the entry exists only to hold the handle that has to be destroyed
        /// before the replacement is created, and to notice when a system stops being submitted.
        std::unordered_map<const void*, ParticleMesh> mParticleMeshes;
        /// Particles submitted on the last call to submit(), for the report line.
        unsigned int mLastParticleCount = 0;
        /// Particle *instances* this frame, as opposed to the quad count above. Only used to hand each one
        /// a distinct object-picking value, offset past the traversal's range so the two cannot collide.
        unsigned int mParticleInstances = 0;

        /// Converts and caches \a geometry against \a material, returning its mesh handle, or 0.
        unsigned long long meshFor(osg::Geometry& geometry, unsigned long long material,
            const SurfaceState& surface, const SceneUtil::RigGeometry* rig);

        /// The memo slot for one \a layer of the geometry at \a address, appended empty if that pair has
        /// not been seen. The returned reference is invalidated by the next call.
        GeometryIdentity& identityFor(std::uintptr_t address, unsigned int layer);

        /// Expands \a rig's grouped influences into the flat per-vertex arrays the runtime wants.
        ///
        /// Fills mWeightScratch and mBoneIndexScratch and returns the bones-per-vertex count, or 0 if the
        /// rig cannot be skinned. The returned count is what both arrays are strided by.
        unsigned int buildSkinning(const SceneUtil::RigGeometry& rig, unsigned int vertexCount);

        /// Resolves \a surface to a material handle, uploading its texture on first use.
        /// Falls back to the untextured default material rather than dropping the drawable.
        ///
        /// @param emissive radiance scale for a self-lit surface. Non-zero only for particles.
        unsigned long long materialFor(const SurfaceState& surface, float emissive = 0.0f);

        /// Uploads \a image, returning the texture hash to reference it by, or 0 if unusable.
        ///
        /// @param colour true for anything whose values are a colour and so want sRGB decoding on sample;
        ///        false for data -- a normal map above all, where a gamma curve applied to what are
        ///        supposed to be vector components tilts every normal toward the surface.
        unsigned long long textureFor(const osg::Image& image, bool colour);

        /// Uploads a roughness texture derived from a specular map, and returns its identity.
        ///
        /// OpenMW's specular map is not a roughness map and cannot be handed over as one: its alpha holds a
        /// Blinn-Phong exponent, so bright means *smooth*, which is the inverse of what Remix reads. The
        /// conversion is the standard one, roughness = sqrt(2 / (shininess + 2)), evaluated per texel into
        /// the red channel because that is the channel the runtime samples
        /// (opaque_surface_material_interaction.slangh: `roughness = roughnessSample.x`).
        ///
        /// The RGB specular tint is discarded. Remix's opaque material is a metalness workflow and has no
        /// specular-colour input, so there is nothing honest to map it to; inventing metallic from its
        /// luminance would turn every shiny painted surface into metal.
        ///
        /// Derived images are cached and owned here, because textureFor keys its upload cache on the image
        /// address and a temporary would both churn uploads and alias freed memory.
        unsigned long long roughnessTextureFor(const osg::Image& specular);
        /// Extracts the height channel from a normal-height map, for Remix's POM slot.
        ///
        /// OpenMW packs height into the alpha of a "normalHeightMap"; Remix wants it as its own texture.
        /// Same conversion discipline as roughnessTextureFor: uncompressed sources only, one derived image
        /// per source, cached by source pointer so a map shared by many meshes converts once.
        ///
        /// White is the outer surface and lower values displace inward, which is the runtime's convention
        /// (rtx_terrain_baker.cpp: "a value of 1.f will have 0 displacement") and also OpenMW's, so the
        /// alpha is copied without inversion.
        unsigned long long heightTextureFor(const osg::Image& normalHeight);

        /// Releases meshes not submitted for a while.
        void evictStaleMeshes();

        RemixRT::Runtime& mRuntime;

        /// The last camera handed to the runtime, kept so resubmitCamera can repeat it. Plain floats in the
        /// order the API takes them, rather than the OSG matrices they came from, so that repeating a frame
        /// cannot re-derive them differently from the frame it is repeating.
        float mLastCameraEye[3] = { 0.f, 0.f, 0.f };
        float mLastCameraForward[3] = { 0.f, -1.f, 0.f };
        float mLastCameraUp[3] = { 0.f, 0.f, 1.f };
        float mLastCameraRight[3] = { 1.f, 0.f, 0.f };
        float mLastCameraFov = 60.f;
        float mLastCameraAspect = 1.7777f;
        float mLastCameraNear = 1.f;
        float mLastCameraFar = 6666.f;
        bool mHaveLastCamera = false;
        unsigned long long mDefaultMaterial = 0;
        unsigned long long mWaterMaterial = 0;
        unsigned long long mProbeMaterial = 0;
        unsigned long long mProbeMesh = 0;
        /// Keyed by the mesh's content hash, which is also the identity Remix knows it by and the key a USD
        /// replacement is authored against. Previously keyed by geometry address, which is why the same
        /// mesh presented a different identity on every run.
        std::unordered_map<unsigned long long, CachedMesh> mMeshes;

        /// Keyed by osg::Geometry address, purely as a memo to keep content hashing off the per-frame path.
        /// Unlike mMeshes this is not an identity -- it is a cache of a lookup, and an address reused by a
        /// different geometry is caught by the revalidation checks in GeometryIdentity.
        ///
        /// One entry per terrain layer, because a chunk's layers all share one osg::Geometry and a
        /// single-entry map made them evict one another -- every layer rebuilt its mesh every frame.
        ///
        /// The layer index lives in the value and not in the key, which the key deliberately used to
        /// carry. retainGeometry has to reach every identity a geometry owns, and it runs at the cull
        /// sites, before any state set has been merged -- so it does not know the layer, and the layer
        /// count is data-driven per chunk rather than bounded, so it cannot enumerate them either. Keying
        /// on the address alone makes that one lookup. The vector holds a single element for everything
        /// that is not terrain, which is nearly all of it.
        std::unordered_map<std::uintptr_t, std::vector<GeometryIdentity>> mGeometryIdentities;
        /// Keyed by osg::Image address. Textures and materials are never evicted: OpenMW's resource
        /// system shares images aggressively and keeps them alive for the session, the set is bounded by
        /// how many distinct textures the game has, and re-uploading one costs a full staging copy.
        /// Keyed by the image address shifted left one, with the colour/linear flag in the low bit.
        std::unordered_map<unsigned long long, CachedTexture> mTextures;
        /// Keyed by texture hash combined with the alpha-test threshold, since those two are all that
        /// currently distinguish one material from another.
        std::unordered_map<unsigned long long, unsigned long long> mMaterials;
        /// Every texture a material references.
        struct MaterialTextures
        {
            /// Needed because a mesh's identity is its geometry hash XOR its material's hash, and Remix's
            /// D3D9 path takes the latter to be the albedo texture hash alone. This host's material handle
            /// deliberately is not that value -- it mixes in surface state so two materials sharing a
            /// texture stay distinct -- so the texture hash has to be carried alongside rather than
            /// recovered from the handle. Recomputing it at mesh build time is not an option: it hashes the
            /// whole mip 0.
            unsigned long long mAlbedo = 0;
            /// Recorded solely so a release can find this material from either of its textures. Nothing
            /// reads it for rendering. Without it the reverse lookup is incomplete in exactly the case a
            /// texture pack makes common -- every normal map is a texture that live materials name and that
            /// an albedo-only index cannot enumerate, so releasing one would strand a material on a
            /// destroyed texture with no way to notice.
            unsigned long long mNormal = 0;
            /// The glow map, recorded for the same reason as mNormal. Its image belongs to the scene and can
            /// die while the albedo lives, so without this the release scan would leave a material naming a
            /// destroyed texture. The derived roughness map needs no equivalent: those images are owned by
            /// the cache that builds them and outlive every material that references one.
            unsigned long long mGlow = 0;
            /// The terrain layer coverage mask, recorded for the same reason as mNormal and with more at
            /// stake. A blend map belongs to one chunk, so these come and go with the terrain rather than
            /// living as long as the session, and every one of them is named by a live material. Leaving
            /// the release scan unable to see them would strand a material per chunk per layer.
            unsigned long long mMask = 0;
        };
        /// Material handle to the textures it references.
        std::unordered_map<unsigned long long, MaterialTextures> mMaterialAlbedoHashes;

        /// Material handle to the uniform opacity its asset asked for, for the few that ask for one.
        ///
        /// The runtime will not take this on a material. opaque_surface_material_interaction.slangh reads
        /// albedoOpacityConstant.a only when no albedo texture is bound and otherwise replaces it with the
        /// texture's own alpha channel, so a material-level opacity is discarded for every textured surface.
        /// The value that does survive is the instance's texture factor, which means the submit path needs
        /// to recover a material property from a mesh handle -- mMeshes gives the material, this gives the
        /// alpha.
        ///
        /// Only surfaces on the blend path with an alpha below 1 get an entry, which measured at 46 in a
        /// session against 762 textures, so a miss is the common case and costs one probe.
        std::unordered_map<unsigned long long, float> mMaterialAlphaScale;

        /// Texture-and-outcome pairs the particle diagnostic has already reported, so it says each once.
        ///
        /// Particles are rebuilt and resubmitted every frame, so an unguarded line here would be thousands a
        /// second. Keyed on the outcome as well as the texture so a system that submits nothing at first and
        /// works later reports both states rather than being silenced by whichever came first.
        std::set<std::string> mParticleDiagSeen;

        /// One texture's classified surface response, memoised so the classification runs once per texture
        /// rather than once per drawable per frame.
        ///
        /// Stores what is consumed rather than the matched rule itself, because the rule type is private to
        /// the implementation file. The pattern is kept only for logging and points into the static rule
        /// table, so it needs no lifetime management; null means no rule matched.
        struct CachedSurfaceResponse
        {
            float mRoughness = 0.0f;
            float mMetallic = 0.0f;
            const char* mPattern = nullptr;
        };

        /// Keyed by osg::Image address, with the same never-evicted lifetime reasoning as mTextures above:
        /// the answer depends only on the image's own filename, which does not change while it is alive.
        std::unordered_map<const osg::Image*, CachedSurfaceResponse> mSurfaceResponses;

        /// Roughness images derived from specular maps, keyed on the specular image they came from.
        ///
        /// Owns them: textureFor keys its cache on the image address, so a derived image has to outlive
        /// every upload that refers to it. A specular map shared by many meshes is converted once.
        std::unordered_map<const osg::Image*, osg::ref_ptr<osg::Image>> mDerivedRoughness;
        /// Height channel split out of a normal-height map. Same lifetime and sharing as mDerivedRoughness.
        std::unordered_map<const osg::Image*, osg::ref_ptr<osg::Image>> mDerivedHeight;
        /// Assembled sprite sheets, keyed on the first frame's image. A null entry records a refusal.
        std::unordered_map<const osg::Image*, osg::ref_ptr<osg::Image>> mSpriteSheets;

        /// Running tally of what the materials actually ended up carrying.
        ///
        /// Exists because "are the PBR textures being used" was previously answerable only by looking at a
        /// screenshot and guessing. The per-material log lines stop after a fixed limit and say nothing
        /// about coverage, so a pack supplying maps for a tenth of its textures and one supplying none look
        /// identical from the outside. These are reported as a proportion of materials built, which is the
        /// number that distinguishes "not wired up" from "wired up, and this scene has few maps".
        std::uint64_t mMaterialsBuilt = 0;
        std::uint64_t mMaterialsWithNormal = 0;
        std::uint64_t mMaterialsWithRoughness = 0;
        std::uint64_t mMaterialsWithEmissive = 0;
        /// Counted apart from mMaterialsWithEmissive, which a surface also joins by being an additive
        /// particle. Only this one says the mesh shipped a glow map.
        std::uint64_t mMaterialsWithGlow = 0;
        std::uint64_t mMaterialSummaryAt = 0;

        /// Classifies a texture's path into a surface response, or returns the memoised answer.
        ///
        /// Worth memoising because it is pure string work -- a lowercased copy of the path, then a
        /// substring scan over fifty rules -- and it sits ahead of the material cache in materialFor, so
        /// every drawable paid for it every frame even when the material itself was already built.
        const CachedSurfaceResponse& surfaceResponseFor(const osg::Image& image);
        /// Keyed by LightSource::getId, which OpenMW already guarantees unique per live light source --
        /// unlike the node address, which is reused as cells page in and out.
        std::unordered_map<int, CachedLight> mLights;
        std::uint64_t mFrame = 0;

    public:
        /// The scene's own frame counter, exposed so the traversal can key per-frame work to the same clock
        /// the submission uses rather than inventing a second one.
        std::uint64_t frameNumber() const { return mFrame; }

    private:
        unsigned int mLastInstanceCount = 0;
        unsigned int mLastLightCount = 0;
        unsigned int mTexturesUploaded = 0;

        /// Identities already handed to CreateTexture, so the same content is never uploaded twice, mapped
        /// to how many mTextures entries currently name each one.
        ///
        /// Separate from mTextures because that map is keyed per osg::Image and several images can share one
        /// identity -- a mod shipping a copy of another's texture, or one file serving both genders of an
        /// outfit. The count is what makes releasing safe: reaching zero is the only proof that no live
        /// image still resolves to this identity, and therefore that destroying it cannot strand a surface.
        ///
        /// An entry must be erased when its texture is destroyed. Leaving it behind is not a leak but
        /// something worse: the lookup above would report the content as already present, hand back a hash
        /// the runtime no longer holds, and never attempt the upload that would fix it.
        std::unordered_map<unsigned long long, unsigned int> mUploadedTextures;
        /// Bytes resident per uploaded identity, and the running total.
        ///
        /// Counts exist for textures but said nothing about memory -- a 2048-square composite and a
        /// 64-square icon incremented the same counter -- so a cache that was visibly growing could not be
        /// weighed against video memory at all. Keyed by identity rather than by image so the dedupe path
        /// does not count the same upload twice.
        std::unordered_map<unsigned long long, std::size_t> mTextureBytes;
        /// Triangles per mesh identity, for the submission budget below.
        std::unordered_map<unsigned long long, unsigned int> mMeshPrimitives;
        /// Sky instances dropped because Remix draws its own sky. Reported in the scene summary.
        unsigned int mSkyInstancesDropped = 0;
        /// Triangles admitted so far this frame, and how many instances the budget turned away.
        unsigned int mPrimitivesSubmitted = 0;
        unsigned int mInstancesOverBudget = 0;
        /// Milliseconds spent encoding terrain composites in the frame in progress, and how many were put
        /// off to a later frame once that budget was spent. Reset per frame with the counters above.
        ///
        /// Composites arrive in bursts as chunks come into view -- measured at up to 82 in one second --
        /// and encoding all of them immediately put 678 ms into a single frame's scene submit. Bounding the
        /// work per frame spreads a burst over several frames instead of stopping the game.
        double mCompositeEncodeMs = 0.0;
        unsigned int mCompositesDeferred = 0;

        /// The most expensive submit since the last scene log, with the state that could explain it.
        ///
        /// A mean cannot describe this and neither can the frame report, which measures submit as one
        /// number. Measured submits run a few milliseconds most frames and spike to 88-168 ms, and one
        /// frame of 97.5 ms was 98.6% accounted for by submit alone -- so the spike is real, it is ours,
        /// and it was the second largest remaining stutter with nothing saying which half of the function
        /// it was in.
        ///
        /// Split into the two halves that do the work, because they fail for unrelated reasons: the
        /// traversal walks the scene graph and its cost tracks how much geometry is loaded, while the flush
        /// hands instances to the runtime and builds acceleration structures for whatever is new. Steady
        /// state is roughly 9,000-11,000 instances with 85 meshes built, and a burst of new meshes is a
        /// very different problem from a traversal that got longer.
        struct WorstSubmit
        {
            double mTotalMs = 0.0;
            double mTraversalMs = 0.0;
            double mFlushMs = 0.0;
            double mCompositeEncodeMs = 0.0;
            unsigned int mInstances = 0;
            unsigned int mMeshesCreated = 0;
            unsigned int mPrimitives = 0;
            unsigned int mCulled = 0;
            std::uint64_t mFrame = 0;
        };
        WorstSubmit mWorstSubmit;

        /// One queued instance, held from drawSubmitted until flushSubmissions.
        ///
        /// The transform is copied by value rather than pointed at. The traversal writes it into a stack
        /// array per drawable, so a pointer would dangle the moment that scope ended.
        struct PendingInstance
        {
            unsigned long long mMesh;
            float mTransform[12];
            unsigned int mCategoryFlags;
            const SceneUtil::RigGeometry* mRig;
            unsigned int mPickingValue;
            /// Uniform opacity for the whole instance, 1 when the material asked for none. Carried
            /// here because the runtime only accepts it per instance -- see drawInstance.
            float mMaterialAlpha;
            float mDistanceSquared;
            unsigned int mPrimitives; ///< Zero for an identity with no recorded triangle count.
            bool mDoubleSided;
            bool mExempt; ///< Admitted regardless of the budget. See flushSubmissions.
        };

        /// This frame's queued instances, cleared at the start of every submit.
        std::vector<PendingInstance> mPendingInstances;

        /// Sort key for one queued instance: what to order by, and which instance it refers to.
        struct SubmissionKey
        {
            float mDistanceSquared; ///< Negative for a budget-exempt instance, so it sorts first.
            unsigned int mIndex; ///< Into mPendingInstances. Also the tie-break, to keep frames stable.
        };

        /// Scratch for flushSubmissions' sort. A member so its capacity survives between frames.
        std::vector<SubmissionKey> mSubmissionOrder;

        /// Sorts the queued instances nearest-first, admits them under the triangle budget, hands over.
        ///
        /// Nearest-first is the whole point, and it is what makes the budget usable rather than merely
        /// protective. Enforced greedily at drawSubmitted time, the budget dropped whatever happened to be
        /// traversed last -- and traversal order for paged chunks is quadtree order, which is spatially
        /// coherent but has nothing to do with distance. So a binding budget deleted an arbitrary wedge of
        /// the world, near geometry included, which is why it could only be set high enough never to bind.
        /// Sorted by distance it degrades as a draw-distance reduction instead, which is a visual trade
        /// worth making and can therefore be set to a number that actually protects the runtime.
        ///
        /// Deferring costs nothing else. Submission order is meaningless to a path tracer -- there is no
        /// depth test and no blend order, the runtime builds an acceleration structure from the whole set --
        /// so when the budget does not bind this reorders the handover and changes nothing observable.
        void flushSubmissions();

        /// Hands one admitted instance to the runtime, resolving bone matrices if it is skinned.
        ///
        /// Split out of drawSubmitted when that became a queue. Called only from flushSubmissions, which is
        /// still inside the frame that queued it -- which is what keeps the rig's bone matrices valid, since
        /// they are current from the update traversal onwards rather than only at the moment of traversal.
        void submitInstanceNow(const PendingInstance& pending);

        /// The frame triangle budget in force, from OPENMW_REMIX_PRIMITIVE_BUDGET or the default below.
        ///
        /// Env-tunable because the right value is an open question that needs measuring in-game rather than
        /// deciding here, and because rebuilding to try a number is a poor way to spend a test run.
        static unsigned int primitiveBudget();

        /// Default ceiling on triangles submitted in one frame.
        ///
        /// **The ceiling the runtime logs is the real one as of 2026-08-18.** It was not before then, and
        /// the history is kept because it inverts the advice below. `PRIMITIVE_INDEX_BIT_COUNT` used to be
        /// 26 with exactly one use -- the log message that printed it -- while the field that actually
        /// constrained the count was the NEE cache's prefix-sum ID at **24** bits: `NEE_CACHE_INVALID_ID`
        /// was `0xffffff` and `update_nee_cache.comp.slang` packed tasks as `(range << 24) | prefixSumID`,
        /// giving a usable range of 16,777,214. So the logged 67,108,863 was fiction and this default sat
        /// 3.3x above what really bound.
        ///
        /// NVIDIA's "Raise primitive id bitcount at cost of reducing range bits", cherry-picked into the
        /// runtime fork, took `PRIMITIVE_INDEX_BIT_COUNT` to **27** and made the NEE cache derive its
        /// packing from it instead of carrying its own width. `NEE_CACHE_INVALID_ID` is now
        /// `PRIMITIVE_INDEX_MAX_VALUE`, the packing is `(range << PRIMITIVE_INDEX_BIT_COUNT) | prefixSumID`,
        /// and the NEE limit is 134,217,726 -- exactly one below the primitive index ceiling of
        /// 134,217,727, because it still reserves all-ones for "invalid". The two limits are now within one
        /// of each other, so there is no hidden tighter one to account for.
        ///
        /// So this default is **2.4x below** the real ceiling rather than 3.3x above it, and the standing
        /// note to re-measure it downwards no longer applies as a safety matter -- that was motivated by
        /// the 16.7M limit, which is gone. Lowering it is now purely a frame-time question. Use
        /// OPENMW_REMIX_PRIMITIVE_BUDGET to try values without a rebuild.
        ///
        /// What exceeding it costs: truncated prefix-sum IDs resolve to a garbage surface and primitive,
        /// which the runtime's own source notes "can cause an out-of-range shared memory access in the
        /// update shader" (`integrator_indirect.slangh`). Measured at 143,278,765 triangles arriving as an
        /// AppHangTransient with three nvlddmkm resets behind it -- and that total still exceeds
        /// 134,217,726, so the widened field does not make that scene safe.
        ///
        /// Set below whatever limit is chosen rather than at it, because this counts what this traversal
        /// hands over and the runtime adds its own replacement geometry on top.
        static constexpr unsigned int kPrimitiveBudget = 56000000u;
        /// Frame each identity's last claim was dropped, for identities nothing claims any more.
        ///
        /// A grace period, not bookkeeping. A material handle is derived deterministically from surface
        /// state, so destroying a material and later rebuilding the identical surface produces the *same*
        /// handle -- and a create sharing a handle with a destroy the runtime still has queued is suppressed
        /// rather than honoured. Destroying the moment a claim reaches zero therefore risks handing back a
        /// handle the runtime has quietly refused, which is most likely exactly where transient surfaces
        /// churn fastest: GUI textures being freed and rebuilt as a menu is opened and closed.
        ///
        /// Waiting also makes most of those destroys unnecessary rather than merely safe. A surface that
        /// comes straight back re-claims its identity within the window and is never destroyed at all.
        std::unordered_map<unsigned long long, std::uint64_t> mOrphanedSince;
        std::size_t mTextureBytesResident = 0;
        std::size_t mTextureBytesPeak = 0;
        /// Textures and materials released since the last report, for the per-frame log.
        unsigned int mTexturesReleased = 0;
        unsigned int mMaterialsReleased = 0;

        /// How many uploads were avoided because the content was already present.
        unsigned int mTexturesShared = 0;

        /// How many times a geometry resolved to a mesh that already existed with identical content.
        ///
        /// Reported because the saving is invisible otherwise: sharing shows up only as a mesh count that
        /// is lower than the instance count, which is also true for plenty of other reasons.
        unsigned int mMeshesShared = 0;
        /// Emitter radius and radiance-times-radius-squared for converted lights. Read from the
        /// environment once at construction so they can be tuned without a rebuild; Remix's own light
        /// options act on its legacy conversion path and cannot reach lights created through the API.
        float mLightRadius = 0.0f;
        /// Mirrors rtx.lightConversionIntensityFactor, which the runtime applies to the lights it converts
        /// itself. Applied here for the same reason and with the same default, so API lights and legacy
        /// ones respond to tuning the same way.
        float mLightIntensityFactor = 0.0f;

        /// Frame the light tuning last changed, and whether that change is still waiting to be logged.
        /// Only used to hold the log back until a drag stops, so the record is of the value settled on.
        std::uint64_t mLightTuningChangedFrame = 0;
        bool mLightTuningPendingLog = false;
        /// Threshold an alpha-blended surface is cut out at when it asks for no explicit test.
        /// Environment-tunable so foliage can be dialled in without a rebuild; 0 disables the
        /// substitution and leaves blended surfaces solid.
        unsigned char mBlendCutout = 0;
        /// How many distinct materials have been described in the log, and the ceiling on that. Bounded
        /// because Morrowind has thousands of textures and the interesting ones are all in the first few
        /// dozen the player walks into.
        unsigned int mMaterialsLogged = 0;
        // Raised from 48 to answer a specific question: how often is one texture used with more than one
        // surface state? That decides whether a material can be identified by its albedo texture hash, the
        // way Remix identifies a D3D9 material, without losing a distinction OpenMW currently makes. At 48
        // the answer was "never in 45 samples", which is not an answer.
        /// Read from the [Remix] "material log limit" setting at construction. 0 switches these lines off.
        unsigned int mMaterialLogLimit = 4096;


        /// Capped like the material log, but higher: the point of it is to be able to look up an arbitrary
        /// hash seen in Remix's texture list, so covering only the first few textures of a session would
        /// miss most of what anyone would want to ask about.
        unsigned int mTexturesLogged = 0;
        /// Read from the [Remix] "texture log limit" setting at construction. 0 switches these lines off.
        unsigned int mTextureLogLimit = 4096;


        /// Same idea for lights, and a smaller sample: the interesting question is whether the derivation
        /// produces sane radiance for a real attenuation curve, and a dozen answers that in one glance.
        unsigned int mLightsLogged = 0;
        static constexpr unsigned int kLightLogLimit = 12;
        /// World-space extent of the instance origins submitted this frame. Logged next to the camera
        /// position, because "geometry is nowhere near the camera" and "geometry is right there but not
        /// being rendered" are different problems and the instance count alone cannot tell them apart.
        double mMin[3] = { 0.0, 0.0, 0.0 };
        double mMax[3] = { 0.0, 0.0, 0.0 };
        bool mHaveExtent = false;
        /// Scratch, reused across meshes so conversion does not allocate per geometry per frame.
        std::vector<RemixRT::Runtime::Vertex> mVertexScratch;
        std::vector<unsigned int> mIndexScratch;
        /// Skinning scratch. The weights and indices are only needed while a mesh is being created, but
        /// the bone matrices are rebuilt for every skinned instance every frame, which is the one place
        /// in this file where a per-frame allocation would actually show up in a profile.
        std::vector<float> mWeightScratch;
        std::vector<unsigned int> mBoneIndexScratch;
        std::vector<osg::Matrixf> mBoneMatrixScratch;
        std::vector<float> mBoneTransformScratch;
        /// Skinned instances submitted on the last call to submit(), and how many were dropped because
        /// their skin was not usable. Reported together: skinned actors going missing is otherwise
        /// indistinguishable from the traversal not reaching them.
        unsigned int mSkinnedInstances = 0;
        /// Meshes handed to the runtime this frame, which is one acceleration structure build each.
        ///
        /// Separate from mMeshes.size(), the cache population, because that number cannot distinguish a
        /// warm cache from rebuilding everything every frame -- and the two differ by the cost of hundreds
        /// of BLAS builds. Particle systems are expected to appear here every frame by construction; static
        /// geometry appearing here every frame is a fault.
        unsigned int mMeshesCreated = 0;

        /// Meshes the per-frame build ceiling turned away this frame, per frame.
        ///
        /// Reported because a deferral is otherwise invisible: the instance simply is not in the scene for a
        /// frame, which looks like a culling or content bug rather than a budget doing its job. A number here
        /// on a cell change is expected; a number here every frame while standing still would mean the
        /// ceiling sits below the standing load and animation is being throttled by it.
        unsigned int mMeshBuildsDeferred = 0;

        /// Drawables the traversal rejected this frame whose mesh was held resident anyway, per frame.
        ///
        /// The counter that says whether retainGeometry is doing anything: against mCulled it reads as
        /// "this many were rejected, this many of them would previously have expired and been rebuilt on
        /// the way back". A retained count near zero while mCulled is in the thousands means the memo
        /// lookup is missing, not that there was nothing to keep.
        unsigned int mMeshesRetained = 0;
        unsigned int mSkinnedDropped = 0;
        /// Bones per vertex of the mesh the last submitGeometry resolved to, so the caller can tell
        /// whether the instance it is about to queue needs bone transforms. Carried on the object rather
        /// than returned because a mesh that failed its skinning is still a usable static mesh, and the
        /// two answers -- handle, and whether it is skinned -- come from the same lookup.
        unsigned int mLastMeshBonesPerVertex = 0;
        /// Drawables the frustum test rejected this frame. Reported so the saving is visible: without it the
        /// only evidence culling is working is an instance count that went down for unstated reasons.
        unsigned int mCulled = 0;
        bool mLoggedFirstSubmit = false;
        bool mLoggedClamp = false;
        /// Whether the last submission found anything, so the transition can be reported rather than
        /// only the first frame -- which happens before the world exists and says nothing useful.
        bool mWasPopulated = false;
    };
}

#endif
