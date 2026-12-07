/* ---------------------------------------------------------------- continuous collision (after the step)
 *
 * Speculative contacts stop straight shots, but a body that turns fast during the step (the solver moves its contact
 * anchors with it) or a very long one on a thin wall can still end inside the wall past its middle; the contact then
 * pushes it out of the far side. So, after the step's positions are written:
 *   1. every awake DYNAMIC body that moved farther than half its size is cast (its end rotation, start -> end
 *      position) against static and kinematic bodies; a body it reaches on the way and ends inside deeper than a
 *      quarter of its size puts it back where it touches (velocity kept: next step's contact takes it from there);
 *   2. then BULLET bodies (VANILLA_PHYSICS_BODY_BULLET) do the same against the other dynamic bodies' final poses.
 * Targets: the pairs the step would collide (layers, triggers, joints: pairWanted); meshes from their front only;
 * a body it already touches at the start is the contacts' job. Per body, in parallel; pass 2 after pass 1: the result
 * does not depend on the thread count.
 * Included from vanilla_physics.c (after phys_cast.inc).
 */

#define CCD_MOVE_FRACTION   0.5f    /* checked when the step moved it more than this x its size */
#define CCD_DEPTH_FRACTION  0.25f   /* put back when it ends deeper than this x its size */

/* The radius of the largest ball inside its core + radius: how far it may move before it can skip a thin wall. */
static float bodyExtent(uint32_t i) {
    const PShape* s = &dShape[i];
    switch (s->type) {
        case VANILLA_PHYSICS_SHAPE_SPHERE:
        case VANILLA_PHYSICS_SHAPE_CAPSULE: return s->radius;
        case VANILLA_PHYSICS_SHAPE_BOX:     return minF(s->half.x, minF(s->half.y, s->half.z));
        case VANILLA_PHYSICS_SHAPE_CONVEX: {
            float r = 1e30f;   /* mass frame: the nearest face plane */
            for (uint32_t f = 0; f < s->hull->faceCount; f++) { r = minF(r, s->hull->faces[f].offset); }
            return r > 0.0f && r < 1e30f ? r : 0.01f;
        }
        default: return 1e30f;   /* mesh: never dynamic */
    }
}

/* Does the body's centre go into / through j's surface on the way (from outside; a mesh: through a triangle's front)?
   The shape cast alone misses a body that already touched j at the start and then slips through a thin one. */
static bool centreCrosses(V3 from, V3 move, float length, uint32_t j) {
    const PShape* s = &dShape[j];
    if (s->type != VANILLA_PHYSICS_SHAPE_MESH) {
        float t;
        V3 n;
        return shapeRaycast(s, dPos[j], dRot[j], from, v3Mul(move, 1.0f / length), length, &t, &n);
    }
    const V3 sc = s->half;   /* mesh space: o + t * d, t in [0, 1] */
    const V3 lo = q4RotateInv(dRot[j], v3Sub(from, dPos[j])), ld = q4RotateInv(dRot[j], move);
    const V3 o = v3(lo.x / sc.x, lo.y / sc.y, lo.z / sc.z), d = v3(ld.x / sc.x, ld.y / sc.y, ld.z / sc.z);
    float t;
    V3 n;
    uint32_t tri;
    if (!meshRaycast(s->mesh, o, d, 1.0f, &t, &n, &tri)) { return false; }
    const PMesh* M = s->mesh;
    const V3 a = M->vertices[M->triangles[tri][0]], b = M->vertices[M->triangles[tri][1]], c = M->vertices[M->triangles[tri][2]];
    const float side = v3Dot(v3Cross(v3Sub(b, a), v3Sub(c, a)), d);
    const bool mirrored = sc.x * sc.y * sc.z < 0.0f;
    return mirrored ? side > 0.0f : side < 0.0f;   /* came in through its front */
}

typedef struct {
    uint32_t self;
    bool bulletPass;
    CastCtx cast;
    bool hit;
    bool crossed;
    CastResult best;
} CcdCtx;

static void ccdTest(CcdCtx* c, uint32_t j) {
    if (j == c->self || !box3Overlap(c->cast.box, dBox[j]) || !pairWanted(c->self, j)) { return; }
    const bool dynamic = dType[j] == VANILLA_PHYSICS_BODY_DYNAMIC;
    if (dynamic != c->bulletPass) { return; }   /* pass 1: static / kinematic; pass 2: dynamic */
    if (dynamic && (dFlags[j] & VANILLA_PHYSICS_BODY_BULLET)) { return; }   /* bullet vs bullet: their contacts */
    const float maxT = c->hit ? c->best.distance : c->cast.maxT;
    CastResult r;
    bool hit;
    if (dShape[j].type == VANILLA_PHYSICS_SHAPE_MESH) {
        hit = castMesh(&c->cast, j, maxT, &r);
    } else {
        const PProxy b = { &dShape[j], dPos[j], dRot[j] };
        const GjkShape B = { &b, NULL, 0 };
        hit = castOne(c->cast.shape, c->cast.p0, c->cast.q, c->cast.u, maxT, &B, dShape[j].radius, &r);
    }
    if (!hit) { return; }
    /* touching at the start: the contacts' job, unless the centre slips through it (then it stays where it was) */
    if (r.distance == 0.0f && !centreCrosses(c->cast.p0, v3Mul(c->cast.u, c->cast.maxT), c->cast.maxT, j)) { return; }
    if (r.distance == 0.0f) { r.normal = v3Neg(c->cast.u); c->crossed = true; }   /* forces the put-back below */
    if (!c->hit || r.distance < c->best.distance) { c->hit = true; c->best = r; }
}

static bool ccdLeaf(void* ctx, const Bvh* b, uint32_t leaf) {
    if (leafCounts(b, leaf)) { ccdTest(ctx, slotDense[b->leafSlot[leaf]]); }
    return true;
}

static void ccdBody(uint32_t i, bool bulletPass) {
    if (dType[i] != VANILLA_PHYSICS_BODY_DYNAMIC || isTrigger(i) || dSleeping[i]) { return; }
    if (bulletPass && !(dFlags[i] & VANILLA_PHYSICS_BODY_BULLET)) { return; }
    const V3 move = v3Sub(dPos[i], dPrevPos[i]);
    const float length = v3Len(move);
    const float extent = bodyExtent(i);
    if (length <= CCD_MOVE_FRACTION * extent) { return; }

    CcdCtx c;
    memset(&c, 0, sizeof(c));
    c.self = i;
    c.bulletPass = bulletPass;
    c.cast.shape = &dShape[i];
    c.cast.p0 = dPrevPos[i];
    c.cast.q = dRot[i];
    c.cast.u = v3Mul(move, 1.0f / length);
    c.cast.maxT = length;
    c.cast.oneSided = true;
    const Box3 from = shapeBounds(&dShape[i], dPrevPos[i], dRot[i]), to = shapeBounds(&dShape[i], dPos[i], dRot[i]);
    c.cast.box = (Box3){ v3Min(from.min, to.min), v3Max(from.max, to.max) };
    bvhQueryBox(&staticTree, c.cast.box, ccdLeaf, &c);
    bvhQueryBox(&movingTree, c.cast.box, ccdLeaf, &c);
    if (bulletPass) { bvhQueryBox(&sleepTree, c.cast.box, ccdLeaf, &c); }
    if (!c.hit) { return; }

    const float approach = -v3Dot(c.cast.u, c.best.normal);   /* how fast it went into the surface, per metre moved */
    const float depth = (length - c.best.distance) * approach;
    if (depth <= CCD_DEPTH_FRACTION * extent && !(c.crossed && c.best.distance == 0.0f)) { return; }   /* the soft contact's ordinary give */
    dPos[i] = v3MulAdd(dPrevPos[i], c.cast.u, c.best.distance);
    dBox[i] = bodyBounds(i);
}

static void ccdJob(void* ctx, uint32_t begin, uint32_t end) {
    const bool bulletPass = *(const bool*)ctx;
    const SolverBody* sb = solverBodies + 1;
    for (uint32_t k = begin; k < end; k++) { ccdBody(sb[k].dense, bulletPass); }
}

static void continuousStep(void) {
    bool bulletPass = false;
    jobsFor(solverCount, BODY_GRAIN, ccdJob, &bulletPass);
    if (bulletCount > 0) {
        bulletPass = true;
        jobsFor(solverCount, BODY_GRAIN, ccdJob, &bulletPass);
    }
}
