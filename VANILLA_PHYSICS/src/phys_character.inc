/* ---------------------------------------------------------------- character controller
 * (included by vanilla_physics.c: it needs the body arrays)
 *
 * Every obstacle near the character becomes a plane (collideShapes with a margin: touching AND nearby surfaces):
 * normal n out of the obstacle, separation s. Moving by d keeps s + d.n >= skin for every plane: the target is
 * projected onto the planes (Gauss-Seidel) = sliding. Motion goes in substeps of at most half the character's
 * thickness (planes are flat approximations; fresh ones every substep), horizontal first, then vertical:
 *   horizontal: too steep slopes count as vertical walls (no climbing them)
 *   down:       walkable slopes count as flat floors (no sliding down them while standing)
 * Blocked while grounded: try a step (up, forward, down onto walkable ground). Then snap down onto the ground.
 */

#define CHAR_CANDIDATES 128
#define CHAR_PLANES     64

typedef struct {
    V3 n;          /* used for the move (may be flattened) */
    V3 real;       /* the surface's own normal */
    float s;       /* separation along n */
    V3 point;
    uint32_t body; /* dense */
} CharPlane;

typedef struct {
    uint32_t self;
    PShape   shape;
    Q4       rot;
    V3       up;
    float    cosSlope, skin, thick;
    uint32_t mask;
    uint32_t cand[CHAR_CANDIDATES];
    uint32_t candCount;
    Box3     box;
} CharCtx;

enum { PASS_REAL, PASS_HORIZONTAL, PASS_DOWN };

static void charCandidate(CharCtx* c, uint32_t i) {
    if (i == c->self || isTrigger(i) || !(c->mask & (1u << dLayer[i])) || !box3Overlap(c->box, dBox[i])) { return; }
    if (c->candCount < CHAR_CANDIDATES) { c->cand[c->candCount++] = i; }
}

static bool charLeaf(void* ctx, const Bvh* b, uint32_t leaf) {
    if (leafCounts(b, leaf)) { charCandidate(ctx, slotDense[b->leafSlot[leaf]]); }
    return true;
}

static void charGather(CharCtx* c) {
    c->candCount = 0;
    bvhQueryBox(&staticTree, c->box, charLeaf, c);
    bvhQueryBox(&movingTree, c->box, charLeaf, c);
    bvhQueryBox(&sleepTree, c->box, charLeaf, c);
    for (uint32_t k = 0; k < pendingCount; k++) {
        if (slotGen[pendingSlot[k]] != pendingGen[k] || dSleeping[slotDense[pendingSlot[k]]]) { continue; }
        charCandidate(c, slotDense[pendingSlot[k]]);
    }
}

/* Planes around the character at p (one per obstacle: its deepest point; a mesh: one per surface direction it
   touches there, e.g. floor + wall + step), shaped for the pass. */
static uint32_t charPlanes(const CharCtx* c, V3 p, float margin, int pass, CharPlane* out) {
    uint32_t n = 0;
    for (uint32_t k = 0; k < c->candCount && n < CHAR_PLANES; k++) {
        const uint32_t i = c->cand[k];
        CManifold cms[CONTACT_MAX_MANIFOLDS];
        uint32_t found;
        if (dShape[i].type == VANILLA_PHYSICS_SHAPE_MESH) {
            found = collideMesh(&c->shape, p, c->rot, &dShape[i], dPos[i], dRot[i], margin, cms);
        } else {
            found = collideShapes(&c->shape, p, c->rot, &dShape[i], dPos[i], dRot[i], margin, &cms[0]) ? 1u : 0u;
        }
        for (uint32_t f = 0; f < found && n < CHAR_PLANES; f++) {
        const CManifold cm = cms[f];
        CharPlane* pl = &out[n++];
        pl->real = v3Neg(cm.normal);   /* the normal points from the character to the obstacle */
        pl->n = pl->real;
        pl->body = i;
        pl->s = cm.p[0].separation;
        pl->point = cm.p[0].point;
        for (uint32_t j = 1; j < cm.count; j++) {
            if (cm.p[j].separation < pl->s) { pl->s = cm.p[j].separation; pl->point = cm.p[j].point; }
        }
        const float u = v3Dot(pl->real, c->up);
        if (pass == PASS_HORIZONTAL && u > 0.0f && u < c->cosSlope) {   /* too steep: a wall */
            const V3 h = v3Sub(pl->real, v3Mul(c->up, u));
            const float len = v3Len(h);
            if (len > 1e-3f) { pl->n = v3Mul(h, 1.0f / len); }
        } else if (pass == PASS_DOWN && u >= c->cosSlope) {             /* walkable: flat */
            pl->n = c->up;
            pl->s = (pl->s - c->skin) / u + c->skin;   /* vertical gap that keeps `skin` along the real normal */
        }
        }
    }
    return n;
}

/* The point closest to target with s + (x - from).n >= skin for every plane. */
static V3 charSolve(const CharCtx* c, V3 from, V3 target, const CharPlane* planes, uint32_t n) {
    V3 x = target;
    for (int it = 0; it < 20; it++) {
        float moved = 0.0f;
        for (uint32_t k = 0; k < n; k++) {
            const float gap = planes[k].s + v3Dot(v3Sub(x, from), planes[k].n) - c->skin;
            if (gap < 0.0f) { x = v3MulAdd(x, planes[k].n, -gap); moved -= gap; }
        }
        if (moved < 1e-6f) { break; }
    }
    return x;
}

/* Move by d in substeps; returns where it ends. */
static V3 charMove(const CharCtx* c, V3 p, V3 d, int pass) {
    const float len = v3Len(d);
    const float sub = 0.5f * c->thick;
    uint32_t steps = len > sub ? (uint32_t)ceilf(len / sub) : 1u;
    if (steps > 32) { steps = 32; }
    const V3 part = v3Mul(d, 1.0f / (float)steps);
    CharPlane planes[CHAR_PLANES];
    for (uint32_t k = 0; k < steps; k++) {
        const uint32_t n = charPlanes(c, p, v3Len(part) + c->skin + 0.02f, pass, planes);
        p = charSolve(c, p, v3Add(p, part), planes, n);
    }
    return p;
}

/* Walkable ground within `reach` under p (the most upward-facing surface). */
static bool charGround(const CharCtx* c, V3 p, float reach, CharPlane* out) {
    CharPlane planes[CHAR_PLANES];
    const uint32_t n = charPlanes(c, p, reach, PASS_REAL, planes);
    float best = c->cosSlope;
    bool found = false;
    for (uint32_t k = 0; k < n; k++) {
        const float u = v3Dot(planes[k].real, c->up);
        if (u >= best && planes[k].s <= reach) { best = u; *out = planes[k]; found = true; }
    }
    return found;
}

static inline V3 pointVelocity(uint32_t i, V3 point) {
    return v3Add(dLinVel[i], v3Cross(dAngVel[i], v3Sub(point, dPos[i])));
}

VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_moveCharacter(BodyID character, const float velocity[3], float dt,
                                                                   const VANILLA_PHYSICS_CharacterSettings* settings,
                                                                   VANILLA_PHYSICS_CharacterState* state) {
    REQUIRE_STARTED();
    if (!velocity || !settings || !state) { return VANILLA_PHYSICS_ERR_NULL_POINTER; }
    uint32_t self;
    if (!resolve(character, &self)) { return VANILLA_PHYSICS_ERR_INVALID_HANDLE; }
    if (dType[self] != VANILLA_PHYSICS_BODY_KINEMATIC || dShape[self].type >= VANILLA_PHYSICS_SHAPE_MESH || !finite3(velocity) || !finite3(settings->up) || !(dt >= 0.0f) || dt > 1.0f) {
        return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT;
    }
    prepareQueries();

    CharCtx c;
    c.self = self;
    c.shape = dShape[self];
    c.rot = dRot[self];
    c.up = v3Len2(v3FromArray(settings->up)) > 1e-6f ? v3Normalize(v3FromArray(settings->up)) : v3(0.0f, 1.0f, 0.0f);
    c.cosSlope = cosF(fminf(fmaxf(settings->maxSlope, 0.0f), 1.5533f));   /* at most 89 deg */
    c.skin = fminf(fmaxf(settings->skin, 0.001f), 0.1f);
    c.mask = settings->layerMask;
    const float stepHeight = fmaxf(settings->stepHeight, 0.0f), snap = fmaxf(settings->snapDistance, 0.0f);
    const float mass = fmaxf(settings->mass, 0.0f);
    c.thick = c.shape.type == VANILLA_PHYSICS_SHAPE_BOX ? fminf(c.shape.half.x, fminf(c.shape.half.y, c.shape.half.z)) : c.shape.radius;
    if (c.thick < 0.02f) { c.thick = 0.02f; }

    const V3 start = dPos[self];
    V3 want = v3Mul(v3FromArray(velocity), dt);

    /* standing on something that moves: go with it */
    const bool wasGrounded = state->grounded != 0;
    uint32_t ground = UINT32_MAX;
    if (wasGrounded && resolve(state->groundBody, &ground) && !isStatic(ground) && !dSleeping[ground]) {
        want = v3MulAdd(want, pointVelocity(ground, start), dt);
    }

    const float vUp = v3Dot(want, c.up);
    const V3 vertical = v3Mul(c.up, vUp), horizontal = v3Sub(want, vertical);
    const float reach = v3Len(want) + stepHeight + snap + c.skin + 0.1f;
    const Box3 at = shapeBounds(&c.shape, start, c.rot);
    c.box.min = v3Sub(at.min, v3(reach, reach, reach));
    c.box.max = v3Add(at.max, v3(reach, reach, reach));
    charGather(&c);

    /* push the dynamic bodies in the way (heavier ones less: min of both masses) */
    state->hitWall = state->hitCeiling = 0;
    {
        CharPlane planes[CHAR_PLANES];
        const uint32_t n = charPlanes(&c, start, v3Len(horizontal) + c.skin + 0.02f, PASS_REAL, planes);
        const V3 vc = v3FromArray(velocity);
        for (uint32_t k = 0; k < n; k++) {
            const CharPlane* pl = &planes[k];
            const float u = v3Dot(pl->real, c.up);
            if (u >= c.cosSlope) { continue; }                                         /* ground */
            if (u < -0.7f) { state->hitCeiling = 1; } else if (pl->s <= c.skin * 2.0f) { state->hitWall = 1; }
            const uint32_t b = pl->body;
            if (dType[b] != VANILLA_PHYSICS_BODY_DYNAMIC || dInvMass[b] <= 0.0f) { continue; }
            const float rel = v3Dot(v3Sub(pointVelocity(b, pl->point), vc), pl->real);   /* closing speed into it */
            if (rel <= 0.0f) { continue; }
            const float m = fminf(mass, 1.0f / dInvMass[b]);
            wakeBody(b);
            const V3 j = v3Mul(pl->real, -m * rel);   /* away from the character */
            dLinVel[b] = v3MulAdd(dLinVel[b], j, dInvMass[b]);
            const Sym3 inv = bodyInvIW(b);
            dAngVel[b] = v3Add(dAngVel[b], sym3Mul(&inv, v3Cross(v3Sub(pl->point, dPos[b]), j)));
        }
    }

    /* walk */
    V3 p = charMove(&c, start, horizontal, PASS_HORIZONTAL);
    const float hLen2 = v3Len2(horizontal);
    if (hLen2 > 1e-10f && stepHeight > 0.0f && wasGrounded && vUp <= 1e-6f) {
        const V3 dir = v3Mul(horizontal, 1.0f / sqrtf(hLen2));
        const float plain = v3Dot(v3Sub(p, start), dir);
        if (plain < sqrtf(hLen2) * 0.98f) {   /* blocked: try a step */
            const V3 up = charMove(&c, start, v3Mul(c.up, stepHeight), PASS_REAL);
            const float rise = v3Dot(v3Sub(up, start), c.up);
            V3 q = charMove(&c, up, horizontal, PASS_HORIZONTAL);
            q = charMove(&c, q, v3Mul(c.up, -rise), PASS_DOWN);
            CharPlane g;
            if (v3Dot(v3Sub(q, start), dir) > plain + 1e-4f && charGround(&c, q, c.skin * 2.0f + 0.005f, &g)) { p = q; }
        }
    }
    p = charMove(&c, p, vertical, vUp < 0.0f ? PASS_DOWN : PASS_REAL);

    /* follow the ground down (walking down a slope / a stair) */
    CharPlane g;
    bool grounded = charGround(&c, p, c.skin * 2.0f + 0.005f, &g);
    if (!grounded && wasGrounded && vUp <= 1e-6f && snap > 0.0f && charGround(&c, p, snap + c.skin, &g)) {
        const V3 q = charMove(&c, p, v3Mul(c.up, -snap), PASS_DOWN);
        if (charGround(&c, q, c.skin * 2.0f + 0.005f, &g)) { p = q; grounded = true; }
    }

    /* settle: out of anything it still overlaps (moving bodies came closer) */
    {
        CharPlane planes[CHAR_PLANES];
        for (int it = 0; it < 2; it++) {
            const uint32_t n = charPlanes(&c, p, c.skin, PASS_REAL, planes);
            p = charSolve(&c, p, p, planes, n);
        }
    }

    /* weight on what it stands on (awake dynamic bodies only: a sleeping crate just holds it) */
    if (grounded && dType[g.body] == VANILLA_PHYSICS_BODY_DYNAMIC && !dSleeping[g.body] && dt > 0.0f) {
        const V3 j = v3Mul(gravity, mass * dt);
        dLinVel[g.body] = v3MulAdd(dLinVel[g.body], j, dInvMass[g.body]);
        const Sym3 inv = bodyInvIW(g.body);
        dAngVel[g.body] = v3Add(dAngVel[g.body], sym3Mul(&inv, v3Cross(v3Sub(g.point, dPos[g.body]), j)));
    }

    /* there now: no interpolation, nothing woken around it (it does not push by overlapping) */
    dPos[self] = p;
    dPrevPos[self] = p;
    dPrevRot[self] = dRot[self];
    dBox[self] = bodyBounds(self);
    const uint32_t leaf = slotLeaf[character.slot];
    if (leaf < movingTree.count && movingTree.leafSlot[leaf] == character.slot && movingTree.leafGen[leaf] == character.generation) {
        bvhRefitLeaf(&movingTree, leaf, dBox[self]);
    }

    state->grounded = grounded ? 1u : 0u;
    if (grounded) {
        const uint32_t slot = dSlot[g.body];
        state->groundBody = (BodyID){ slot, slotGen[slot] };
        state->groundUserData = dUser[g.body];
        v3ToArray(g.real, state->groundNormal);
        v3ToArray(g.point, state->groundPoint);
        v3ToArray(isStatic(g.body) ? v3(0.0f, 0.0f, 0.0f) : pointVelocity(g.body, p), state->groundVelocity);
    } else {
        memset(&state->groundBody, 0, sizeof(state->groundBody));
        state->groundUserData = 0;
        memset(state->groundNormal, 0, sizeof(state->groundNormal));
        memset(state->groundPoint, 0, sizeof(state->groundPoint));
        memset(state->groundVelocity, 0, sizeof(state->groundVelocity));
    }
    v3ToArray(dt > 0.0f ? v3Mul(v3Sub(p, start), 1.0f / dt) : v3(0.0f, 0.0f, 0.0f), state->velocity);
    return VANILLA_PHYSICS_SUCCESS;
}
