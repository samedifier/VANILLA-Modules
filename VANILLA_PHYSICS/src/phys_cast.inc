/* ---------------------------------------------------------------- shape casts + raycastAll
 *
 * A shape moved along a straight line (it does not turn). Against one convex target (a body's core or a mesh
 * triangle) the moving shape and the target form a convex obstacle, so the cast is a ray against it: at the closest
 * points the plane through the target's point with the closest-points normal separates them, the ray cannot hit
 * before that plane, and it is reached after gap / (direction . normal). That step is safe and converges in a few
 * GJK calls (van den Bergen's GJK ray cast, done with gjkPenetration). Moving away (direction . normal <= 0) = no hit.
 * Touching at the start: a hit at distance 0, normal from EPA.
 * Deterministic: closest = smallest distance, ties: lower body slot; castAll sorts the same way.
 * Included from vanilla_physics.c (after overlap).
 */

#define CAST_GAP      0.0005f   /* closer than this = touching */
#define CAST_ITER     32
#define CAST_TRIS     256       /* triangles per mesh body on the stack; more: one heap buffer */

typedef struct {
    float distance;
    V3 normal;    /* the target's surface, toward the cast shape */
    V3 point;     /* on the target's surface */
} CastResult;

/* The cast shape at p0 + u * t against one target core (radius rB). u unit (or zero with maxT 0). */
static bool castOne(const PShape* s, V3 p0, Q4 q, V3 u, float maxT, const GjkShape* target, float rB, CastResult* out) {
    const float r = s->radius + rB;
    float t = 0.0f;
    for (int iter = 0; iter < CAST_ITER; iter++) {
        const PProxy a = { s, v3MulAdd(p0, u, t), q };
        const GjkShape A = { &a, NULL, 0 };
        V3 n, wa, wb;
        const float gap = gjkPenetration(&A, target, &n, &wa, &wb) - r;   /* n: from the cast shape to the target */
        if (gap <= CAST_GAP) {
            out->distance = t;
            out->normal = v3Neg(n);
            out->point = v3Sub(wb, v3Mul(n, rB));
            return true;
        }
        const float approach = v3Dot(u, n);
        if (approach <= 1e-6f) { return false; }                     /* moving away / alongside: never closer */
        t += (gap - 0.5f * CAST_GAP) / approach;                      /* the separating plane: safe */
        if (t > maxT) { return false; }
    }
    return false;   /* did not converge (grazing): treated as a miss */
}

typedef struct {
    const PShape* shape;
    V3 p0, u;
    Q4 q;
    float maxT;
    Box3 box;          /* swept bounds */
    uint32_t mask;
    BodyID ignore;
    bool all;
    bool oneSided;     /* CCD: mesh triangles count only from their front (as contacts do) */
    /* closest */
    bool hit;
    uint32_t dense;
    CastResult best;
    /* all */
    VANILLA_PHYSICS_ShapeHit* out;
    uint32_t capacity, found;
} CastCtx;

/* The closest hit on a mesh body (its triangles in the swept box). */
static bool castMesh(CastCtx* c, uint32_t i, float maxT, CastResult* out) {
    const PShape* mesh = &dShape[i];
    const PMesh* M = mesh->mesh;
    const V3 sc = mesh->half, pm = dPos[i];
    const Q4 qm = dRot[i];
    const Box3 wb = c->box;   /* the swept box into the mesh's unscaled space (same as the contact code) */
    const V3 wc = v3Mul(v3Add(wb.min, wb.max), 0.5f);
    const V3 we = v3Mul(v3Sub(wb.max, wb.min), 0.5f);
    const V3 lc = q4RotateInv(qm, v3Sub(wc, pm));
    const V3 ax = q4RotateInv(qm, v3(1.0f, 0.0f, 0.0f)), ay = q4RotateInv(qm, v3(0.0f, 1.0f, 0.0f)), az = q4RotateInv(qm, v3(0.0f, 0.0f, 1.0f));
    const V3 le = v3Add(v3Add(v3Mul(v3Abs(ax), we.x), v3Mul(v3Abs(ay), we.y)), v3Mul(v3Abs(az), we.z));
    const V3 mc = v3(lc.x / sc.x, lc.y / sc.y, lc.z / sc.z);
    const V3 me = v3(le.x / fabsf(sc.x), le.y / fabsf(sc.y), le.z / fabsf(sc.z));
    const Box3 query = { v3Sub(mc, me), v3Add(mc, me) };

    uint32_t stack[CAST_TRIS];
    uint32_t* tris = stack;
    uint32_t count = meshQueryBox(M, query, stack, CAST_TRIS);
    if (count > CAST_TRIS) {
        tris = malloc(sizeof(uint32_t) * count);
        if (tris == NULL) { tris = stack; count = CAST_TRIS; }
        else { meshQueryBox(M, query, tris, count); }
    }
    bool hit = false;
    const bool mirrored = sc.x * sc.y * sc.z < 0.0f;   /* winding flips: so do the fronts */
    for (uint32_t f = 0; f < count; f++) {   /* tree order: deterministic; a nearer hit shortens the rest */
        V3 v[3];
        for (int k = 0; k < 3; k++) {
            const V3 p = M->vertices[M->triangles[tris[f]][mirrored ? (3 - k) % 3 : k]];
            v[k] = v3Add(pm, q4Rotate(qm, v3(p.x * sc.x, p.y * sc.y, p.z * sc.z)));
        }
        const V3 cr = v3Cross(v3Sub(v[1], v[0]), v3Sub(v[2], v[0]));
        if (v3Len2(cr) < 1e-20f) { continue; }
        if (c->oneSided && (v3Dot(v3Sub(c->p0, v[0]), cr) < 0.0f || v3Dot(c->u, cr) >= 0.0f)) { continue; }   /* behind it / leaving it */
        const GjkShape T = { NULL, v, 3 };
        CastResult r;
        if (castOne(c->shape, c->p0, c->q, c->u, maxT, &T, 0.0f, &r) && (!hit || r.distance < out->distance)) {
            *out = r;
            hit = true;
            maxT = r.distance;
        }
    }
    if (tris != stack) { free(tris); }
    return hit;
}

static int compareShapeHits(const void* x, const void* y);

static void castTest(CastCtx* c, uint32_t i) {
    if (!(c->mask & (1u << dLayer[i])) || isTrigger(i) || !box3Overlap(c->box, dBox[i])) { return; }
    if (dSlot[i] == c->ignore.slot && slotGen[dSlot[i]] == c->ignore.generation && c->ignore.generation != 0) { return; }
    const float maxT = c->all || !c->hit ? c->maxT : c->best.distance;
    CastResult r;
    bool hit;
    if (dShape[i].type == VANILLA_PHYSICS_SHAPE_MESH) {
        hit = castMesh(c, i, maxT, &r);
    } else {
        const PProxy b = { &dShape[i], dPos[i], dRot[i] };
        const GjkShape B = { &b, NULL, 0 };
        hit = castOne(c->shape, c->p0, c->q, c->u, maxT, &B, dShape[i].radius, &r);
    }
    if (!hit) { return; }
    if (c->all) {   /* full: the farthest kept one makes room for a nearer one */
        uint32_t at = c->found;
        if (at >= c->capacity) {
            at = UINT32_MAX;
            for (uint32_t k = 0; k < c->capacity; k++) {
                const VANILLA_PHYSICS_ShapeHit cand = { .body = { dSlot[i], 0 }, .distance = r.distance };
                if (compareShapeHits(&cand, &c->out[k]) < 0 && (at == UINT32_MAX || compareShapeHits(&c->out[k], &c->out[at]) > 0)) { at = k; }
            }
        }
        if (at != UINT32_MAX) {
            VANILLA_PHYSICS_ShapeHit* h = &c->out[at];
            h->body = (BodyID){ dSlot[i], slotGen[dSlot[i]] };
            h->userData = dUser[i];
            v3ToArray(r.point, h->point);
            v3ToArray(r.normal, h->normal);
            h->distance = r.distance;
        }
        c->found++;
        return;
    }
    if (!c->hit || r.distance < c->best.distance || (r.distance == c->best.distance && dSlot[i] < dSlot[c->dense])) {
        c->hit = true;
        c->dense = i;
        c->best = r;
    }
}

static bool castLeaf(void* ctx, const Bvh* b, uint32_t leaf) {
    if (leafCounts(b, leaf)) { castTest(ctx, slotDense[b->leafSlot[leaf]]); }
    return true;
}

static int compareShapeHits(const void* x, const void* y) {
    const VANILLA_PHYSICS_ShapeHit* a = x;
    const VANILLA_PHYSICS_ShapeHit* b = y;
    if (a->distance != b->distance) { return a->distance < b->distance ? -1 : 1; }
    return a->body.slot < b->body.slot ? -1 : (a->body.slot > b->body.slot);
}

static VANILLA_PHYSICS_RESULT castRun(CastCtx* c, PShape* s, const VANILLA_PHYSICS_Shape* shape, const float position[3],
                                      const float rotation[3], const float direction[3], float maxDistance) {
    if (!shape || !position || !direction) { return VANILLA_PHYSICS_ERR_NULL_POINTER; }
    if (!finite3(position) || !finite3(direction) || (rotation && !finite3(rotation)) || !(maxDistance >= 0.0f) || !isfinite(maxDistance)) {
        return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT;
    }
    if (!shapeFromDesc(shape, s) || s->type == VANILLA_PHYSICS_SHAPE_MESH) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    prepareQueries();
    c->shape = s;
    poseToBody(s, v3FromArray(position), rotation ? q4FromEuler(rotation) : q4Identity(), &c->p0, &c->q);
    c->u = v3Normalize(v3FromArray(direction));
    c->maxT = v3Len2(c->u) > 0.0f ? maxDistance : 0.0f;   /* no direction: only what it touches where it is */
    const Box3 from = shapeBounds(s, c->p0, c->q);
    const Box3 to = shapeBounds(s, v3MulAdd(c->p0, c->u, c->maxT), c->q);
    const V3 pad = v3(CAST_GAP, CAST_GAP, CAST_GAP);
    c->box = (Box3){ v3Sub(v3Min(from.min, to.min), pad), v3Add(v3Max(from.max, to.max), pad) };
    bvhQueryBox(&staticTree, c->box, castLeaf, c);
    bvhQueryBox(&movingTree, c->box, castLeaf, c);
    bvhQueryBox(&sleepTree, c->box, castLeaf, c);
    for (uint32_t k = 0; k < pendingCount; k++) {
        if (slotGen[pendingSlot[k]] != pendingGen[k] || dSleeping[slotDense[pendingSlot[k]]]) { continue; }
        castTest(c, slotDense[pendingSlot[k]]);
    }
    return VANILLA_PHYSICS_SUCCESS;
}

VANILLA_EXPORT bool VANILLA_PHYSICS_shapecast(const VANILLA_PHYSICS_Shape* shape, const float position[3], const float rotation[3],
                                              const float direction[3], float maxDistance, uint32_t layerMask, BodyID ignore,
                                              VANILLA_PHYSICS_ShapeHit* outHit) {
    if (!didstart) { return false; }
    CastCtx c;
    memset(&c, 0, sizeof(c));
    c.mask = layerMask;
    c.ignore = ignore;
    PShape s;
    if (castRun(&c, &s, shape, position, rotation, direction, maxDistance) != VANILLA_PHYSICS_SUCCESS || !c.hit) { return false; }
    if (outHit) {
        const uint32_t slot = dSlot[c.dense];
        outHit->body = (BodyID){ slot, slotGen[slot] };
        outHit->userData = dUser[c.dense];
        v3ToArray(c.best.point, outHit->point);
        v3ToArray(c.best.normal, outHit->normal);
        outHit->distance = c.best.distance;
    }
    return true;
}

VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_shapecastAll(const VANILLA_PHYSICS_Shape* shape, const float position[3], const float rotation[3],
                                                                   const float direction[3], float maxDistance, uint32_t layerMask, BodyID ignore,
                                                                   VANILLA_PHYSICS_ShapeHit* outHits, uint32_t capacity, uint32_t* outCount) {
    REQUIRE_STARTED();
    if (!outCount || (capacity && !outHits)) { return VANILLA_PHYSICS_ERR_NULL_POINTER; }
    *outCount = 0;
    CastCtx c;
    memset(&c, 0, sizeof(c));
    c.mask = layerMask;
    c.ignore = ignore;
    c.all = true;
    c.out = outHits;
    c.capacity = capacity;
    PShape s;
    const VANILLA_PHYSICS_RESULT result = castRun(&c, &s, shape, position, rotation, direction, maxDistance);
    if (result != VANILLA_PHYSICS_SUCCESS) { return result; }
    /* the closest `capacity` hits, sorted by distance, then slot; outCount = all of them */
    const uint32_t kept = c.found < capacity ? c.found : capacity;
    if (kept > 1) { qsort(outHits, kept, sizeof(*outHits), compareShapeHits); }
    *outCount = c.found;
    return VANILLA_PHYSICS_SUCCESS;
}

/* ---------------------------------------------------------------- raycastAll */

typedef struct {
    V3 origin, dir;
    uint32_t mask;
    float maxT;
    VANILLA_PHYSICS_RayHit* out;
    uint32_t capacity, found;
} RayAllCtx;

static int compareRayHits(const void* x, const void* y);

static void rayAllTest(RayAllCtx* c, uint32_t i) {
    if (!(c->mask & (1u << dLayer[i])) || isTrigger(i)) { return; }
    float t;
    V3 n;
    if (!shapeRaycast(&dShape[i], dPos[i], dRot[i], c->origin, c->dir, c->maxT, &t, &n)) { return; }
    uint32_t at = c->found;   /* full: the farthest kept one makes room for a nearer one */
    if (at >= c->capacity) {
        at = UINT32_MAX;
        for (uint32_t k = 0; k < c->capacity; k++) {
            const VANILLA_PHYSICS_RayHit cand = { .body = { dSlot[i], 0 }, .distance = t };
            if (compareRayHits(&cand, &c->out[k]) < 0 && (at == UINT32_MAX || compareRayHits(&c->out[k], &c->out[at]) > 0)) { at = k; }
        }
    }
    if (at != UINT32_MAX) {
        VANILLA_PHYSICS_RayHit* h = &c->out[at];
        h->body = (BodyID){ dSlot[i], slotGen[dSlot[i]] };
        h->userData = dUser[i];
        v3ToArray(v3MulAdd(c->origin, c->dir, t), h->point);
        v3ToArray(n, h->normal);
        h->distance = t;
    }
    c->found++;
}

static bool rayAllLeaf(void* ctx, const Bvh* b, uint32_t leaf, float* maxT) {
    (void)maxT;   /* every hit: the ray is never shortened */
    if (leafCounts(b, leaf)) { rayAllTest(ctx, slotDense[b->leafSlot[leaf]]); }
    return true;
}

static int compareRayHits(const void* x, const void* y) {
    const VANILLA_PHYSICS_RayHit* a = x;
    const VANILLA_PHYSICS_RayHit* b = y;
    if (a->distance != b->distance) { return a->distance < b->distance ? -1 : 1; }
    return a->body.slot < b->body.slot ? -1 : (a->body.slot > b->body.slot);
}

VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_raycastAll(const float origin[3], const float direction[3], float maxDistance, uint32_t layerMask,
                                                                 VANILLA_PHYSICS_RayHit* outHits, uint32_t capacity, uint32_t* outCount) {
    REQUIRE_STARTED();
    if (!origin || !direction || !outCount || (capacity && !outHits)) { return VANILLA_PHYSICS_ERR_NULL_POINTER; }
    *outCount = 0;
    if (!finite3(origin) || !finite3(direction) || !(maxDistance >= 0.0f) || !isfinite(maxDistance)) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    const V3 dir = v3Normalize(v3FromArray(direction));
    if (v3Len2(dir) == 0.0f) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    prepareQueries();
    RayAllCtx c = { v3FromArray(origin), dir, layerMask, maxDistance, outHits, capacity, 0 };
    bvhRaycast(&staticTree, c.origin, dir, maxDistance, rayAllLeaf, &c);
    bvhRaycast(&movingTree, c.origin, dir, maxDistance, rayAllLeaf, &c);
    bvhRaycast(&sleepTree, c.origin, dir, maxDistance, rayAllLeaf, &c);
    for (uint32_t k = 0; k < pendingCount; k++) {
        if (slotGen[pendingSlot[k]] != pendingGen[k] || dSleeping[slotDense[pendingSlot[k]]]) { continue; }
        rayAllTest(&c, slotDense[pendingSlot[k]]);
    }
    const uint32_t kept = c.found < capacity ? c.found : capacity;
    if (kept > 1) { qsort(outHits, kept, sizeof(*outHits), compareRayHits); }
    *outCount = c.found;
    return VANILLA_PHYSICS_SUCCESS;
}
