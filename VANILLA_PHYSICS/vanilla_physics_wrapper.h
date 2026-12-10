/*
 * VANILLA Modules
 * Copyright (C) 2026 Samed
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 2 only,
 * as published by the Free Software Foundation.
 * With the ANYCORE/VANILLA linking exception: programs that link or load this library
 * may keep their own license (see the LICENSE file).
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 *
 * See the LICENSE file for the full license text.
 */

#ifndef VANILLA_PHYSICS_WRAPPER_H
#define VANILLA_PHYSICS_WRAPPER_H

#include "primitives.h"

#include <stdbool.h>
#include <stdint.h>
#ifndef VANILLA_DLOPEN_RAW
    #if defined(_WIN32)
        #ifndef WIN32_LEAN_AND_MEAN
            #define WIN32_LEAN_AND_MEAN
        #endif
        #include <windows.h>
        #define VANILLA_DLOPEN_RAW(path)    ((void*)LoadLibraryA(path))
        #define VANILLA_DLSYM_RAW(h, name)  ((void*)GetProcAddress((HMODULE)(h), (name)))
        #define VANILLA_DLCLOSE_RAW(h)      FreeLibrary((HMODULE)(h))
        #define VANILLA_LIBRARY_EXTENSION   ".dll"
    #else
        #include <dlfcn.h>
        #define VANILLA_DLOPEN_RAW(path)    VANILLA_DLOPEN_RAW(path)
        #define VANILLA_DLSYM_RAW(h, name)  dlsym((h), (name))
        #define VANILLA_DLCLOSE_RAW(h)      dlclose(h)
        #define VANILLA_LIBRARY_EXTENSION   ".so"
    #endif
#endif

#ifndef __VANILLA_WRAPPER_REDEF
#define __VANILLA_WRAPPER_REDEF
#define VANILLA_DLOPEN(path)          VANILLA_DLOPEN_RAW(path)
#define VANILLA_DLSYM(h, name, field) (*(void**)(&field) = VANILLA_DLSYM_RAW((h), (name)))
#define VANILLA_DLCLOSE(h)            VANILLA_DLCLOSE_RAW(h)
#endif

typedef struct { uint32_t slot; uint16_t generation; } BodyID;   /* generation 0 = none */

/* Rotations are Euler angles in radians, R = Rx * Ry * Rz (ANYCORE / VANILLA convention). */

typedef enum {
    VANILLA_PHYSICS_BODY_STATIC = 0,   /* never moves by itself (level geometry) */
    VANILLA_PHYSICS_BODY_KINEMATIC,    /* moved by its velocity / by the game, pushes but is never pushed */
    VANILLA_PHYSICS_BODY_DYNAMIC       /* simulated: gravity, collisions, friction, bounce */
} VANILLA_PHYSICS_BODY_TYPE;

typedef enum {
    VANILLA_PHYSICS_SHAPE_SPHERE = 0,  /* radius */
    VANILLA_PHYSICS_SHAPE_BOX,         /* halfExtents */
    VANILLA_PHYSICS_SHAPE_CAPSULE,     /* radius + halfHeight: segment from -halfHeight to +halfHeight on local Y */
    VANILLA_PHYSICS_SHAPE_MESH,        /* mesh (createMesh) * scale: static / kinematic bodies only, not a trigger,
                                          not an overlap query shape */
    VANILLA_PHYSICS_SHAPE_CONVEX       /* convex hull (createConvex): any body type, triggers, overlap queries */
} VANILLA_PHYSICS_SHAPE_TYPE;

typedef struct {
    uint32_t type;           /* VANILLA_PHYSICS_SHAPE_TYPE */
    float radius;
    float halfHeight;
    float halfExtents[3];
    union {
        uint32_t mesh;       /* MESH: a createMesh handle */
        uint32_t convex;     /* CONVEX: a createConvex handle (its points were already scaled; scale is ignored) */
    };
    float scale[3];          /* MESH: per axis, applied before the body's rotation (0, 0, 0 = 1, 1, 1; no zero axis) */
} VANILLA_PHYSICS_Shape;

#define VANILLA_PHYSICS_BODY_NO_GRAVITY (1u << 0)
#define VANILLA_PHYSICS_BODY_MATERIAL   (1u << 1)   /* friction / restitution as given (else 0.6 / 0) */
#define VANILLA_PHYSICS_BODY_TRIGGER    (1u << 2)   /* pushes nothing, is pushed by nothing: reports what enters / leaves
                                                       it (moving bodies only; never sleeps; rays / overlaps skip it) */
#define VANILLA_PHYSICS_BODY_DAMPING    (1u << 3)   /* linearDamping / angularDamping as given (else 0 / 0.05) */
#define VANILLA_PHYSICS_BODY_CONTACT_EVENTS (1u << 4) /* its contacts are reported (getContactEvents / getBodyContacts) */
#define VANILLA_PHYSICS_BODY_BULLET     (1u << 5)   /* fast body: its continuous check also covers other dynamic bodies
                                                       (every dynamic body has it against static / kinematic ones) */
#define VANILLA_PHYSICS_ALL_LAYERS      0xFFFFFFFFu

/* Freeze (BodyDesc.freeze, setBodyFreeze): a dynamic body does not move along / turn about these WORLD axes. */
#define VANILLA_PHYSICS_FREEZE_POS_X (1u << 0)
#define VANILLA_PHYSICS_FREEZE_POS_Y (1u << 1)
#define VANILLA_PHYSICS_FREEZE_POS_Z (1u << 2)
#define VANILLA_PHYSICS_FREEZE_ROT_X (1u << 3)
#define VANILLA_PHYSICS_FREEZE_ROT_Y (1u << 4)
#define VANILLA_PHYSICS_FREEZE_ROT_Z (1u << 5)
#define VANILLA_PHYSICS_FREEZE_POSITION (VANILLA_PHYSICS_FREEZE_POS_X | VANILLA_PHYSICS_FREEZE_POS_Y | VANILLA_PHYSICS_FREEZE_POS_Z)
#define VANILLA_PHYSICS_FREEZE_ROTATION (VANILLA_PHYSICS_FREEZE_ROT_X | VANILLA_PHYSICS_FREEZE_ROT_Y | VANILLA_PHYSICS_FREEZE_ROT_Z)

typedef struct {
    uint32_t type;                 /* VANILLA_PHYSICS_BODY_TYPE */
    uint32_t flags;                /* VANILLA_PHYSICS_BODY_* */
    VANILLA_PHYSICS_Shape shape;
    float position[3];
    float rotation[3];
    float linearVelocity[3];
    float angularVelocity[3];      /* radians / s, world axes */
    uint32_t layer;                /* 0..31, queries filter by a mask of layers */
    uint64_t userData;             /* the game's (e.g. which scene group the body moves) */
    float mass;                    /* kg, dynamic bodies; 0 = 1 kg. Inertia comes from the shape. */
    float friction;                /* with VANILLA_PHYSICS_BODY_MATERIAL: >= 0 (pair: sqrt(a * b)) */
    float restitution;             /* with VANILLA_PHYSICS_BODY_MATERIAL: 0 .. 1 bounce (pair: the larger) */
    float linearDamping;           /* with VANILLA_PHYSICS_BODY_DAMPING: >= 0, 1/s (Unity's Drag) */
    float angularDamping;          /* with VANILLA_PHYSICS_BODY_DAMPING: >= 0, 1/s (Unity's Angular Drag) */
    uint32_t freeze;               /* VANILLA_PHYSICS_FREEZE_* (dynamic bodies) */
} VANILLA_PHYSICS_BodyDesc;

/* Trigger events (getTriggerEvents): a moving body (dynamic / kinematic) started / stopped touching a trigger.
   A body that falls asleep inside stays inside; a destroyed one gets an END. */
#define VANILLA_PHYSICS_TRIGGER_BEGIN 0u
#define VANILLA_PHYSICS_TRIGGER_END   1u
typedef struct {
    BodyID trigger;
    BodyID other;
    uint64_t triggerUserData;
    uint64_t otherUserData;
    uint32_t type;                 /* VANILLA_PHYSICS_TRIGGER_* */
} VANILLA_PHYSICS_TriggerEvent;

/* Contact events (getContactEvents): two bodies started / stopped touching, where at least one of them has
   VANILLA_PHYSICS_BODY_CONTACT_EVENTS (setBodyContactEvents). Touching = the solver pushed them apart this step, or
   they are closer than 5 mm. Pairs resting asleep stay touching; a destroyed body gets an END. One event per pair and
   step. Character controllers (moveCharacter) are not contacts. a.slot < b.slot. */
#define VANILLA_PHYSICS_CONTACT_BEGIN 0u
#define VANILLA_PHYSICS_CONTACT_END   1u
typedef struct {
    BodyID a;
    BodyID b;
    uint64_t userDataA;
    uint64_t userDataB;
    uint32_t type;                 /* VANILLA_PHYSICS_CONTACT_* */
    float point[3];                /* world, where they touch (END: where they last did) */
    float normal[3];               /* unit, from a to b */
    float approachSpeed;           /* BEGIN: m/s they closed along the normal just before (>= 0; impact sounds) */
    float impulse;                 /* BEGIN: impact strength, N*s = approachSpeed x the pair's reduced mass
                                      (what stops the approach; a heavy body hits harder); END: 0 */
} VANILLA_PHYSICS_ContactEvent;

/* Joints (createJoint): hold two bodies together, or a body to the world (bodyB generation 0).
     FIXED     welds them: the pose they have at creation is kept.
     HINGE     turns about one axis through the anchor (door, wheel): LIMIT = angle range, MOTOR = target speed.
     BALL      turns any way about the anchor (chain link, pendulum).
     DISTANCE  keeps the two anchors apart: no flag = a rod (length), LIMIT = a rope / range (lower..upper),
               SPRING = a spring to length (springHertz, springDamping), with LIMIT too if wanted.
   Anchors / axis are WORLD values at creation (the bodies' poses then are the rest pose). Joined bodies do not
   collide with each other unless JOINT_COLLIDE. A joint breaks (destroyed, a JointEvent) when the force / torque it
   holds with passes breakForce / breakTorque. Destroying a body destroys its joints (no event). Solved before the
   contacts in every substep, in creation-slot order (deterministic for any thread count). */
typedef struct { uint32_t slot; uint16_t generation; } JointID;   /* generation 0 = none */

#define VANILLA_PHYSICS_JOINT_FIXED    0u
#define VANILLA_PHYSICS_JOINT_HINGE    1u
#define VANILLA_PHYSICS_JOINT_BALL     2u
#define VANILLA_PHYSICS_JOINT_DISTANCE 3u

#define VANILLA_PHYSICS_JOINT_COLLIDE (1u << 0)   /* the joined bodies still collide with each other */
#define VANILLA_PHYSICS_JOINT_LIMIT   (1u << 1)   /* HINGE: lower / upper angle; DISTANCE: lower / upper length */
#define VANILLA_PHYSICS_JOINT_MOTOR   (1u << 2)   /* HINGE: motorSpeed with at most maxMotorTorque */
#define VANILLA_PHYSICS_JOINT_SPRING  (1u << 3)   /* DISTANCE: spring to length */

typedef struct {
    uint32_t type;                 /* VANILLA_PHYSICS_JOINT_FIXED .. DISTANCE */
    uint32_t flags;                /* VANILLA_PHYSICS_JOINT_COLLIDE | LIMIT | MOTOR | SPRING */
    BodyID bodyA;
    BodyID bodyB;                  /* generation 0: the world */
    float anchor[3];               /* world: the pivot (FIXED / HINGE / BALL); DISTANCE: A's end */
    float anchorB[3];              /* DISTANCE: B's end (world); others: unused */
    float axis[3];                 /* HINGE: world axis (any length but 0) */
    float lower, upper;            /* LIMIT: HINGE radians in [-pi, pi] (A's turn relative to B, 0 = as created);
                                      DISTANCE metres */
    float motorSpeed;              /* HINGE MOTOR: rad/s, A relative to B about the axis (right hand) */
    float maxMotorTorque;          /* N*m */
    float length;                  /* DISTANCE: rest length; <= 0: the anchors' distance at creation */
    float springHertz;             /* DISTANCE SPRING: stiffness as a frequency, Hz (> 0) */
    float springDamping;           /* damping ratio: 0 bouncy .. 1 no overshoot */
    float breakForce;              /* N; 0 = unbreakable */
    float breakTorque;             /* N*m; 0 = unbreakable */
    uint64_t userData;
} VANILLA_PHYSICS_JointDesc;

typedef struct {
    float angle;                   /* HINGE: A's turn relative to B from the rest pose, radians (-pi, pi] */
    float length;                  /* DISTANCE: the anchors' distance now */
    float force;                   /* N it held with in the last step */
    float torque;                  /* N*m */
} VANILLA_PHYSICS_JointState;

typedef struct {                   /* a joint broke (it is destroyed) */
    JointID joint;
    BodyID a, b;
    uint64_t userData;
    float force, torque;           /* what broke it */
} VANILLA_PHYSICS_JointEvent;

typedef struct {
    BodyID body;
    uint64_t userData;
    float point[3];
    float normal[3];
    float distance;
} VANILLA_PHYSICS_RayHit;

/* Shape casts (shapecast / shapecastAll): the cast shape moved along a line touches a body. */
typedef struct {
    BodyID body;
    uint64_t userData;
    float point[3];               /* on the hit body's surface, world */
    float normal[3];              /* that surface's normal, toward the cast shape */
    float distance;               /* how far the shape moved before touching (0 = touching where it started) */
} VANILLA_PHYSICS_ShapeHit;

/* getTransforms: where a moving body should be drawn this frame (interpolated). */
typedef struct {
    BodyID body;
    uint64_t userData;
    float position[3];
    float rotation[3];
} VANILLA_PHYSICS_BodyTransform;

typedef struct {
    uint32_t bodyCount;
    uint32_t staticCount;
    uint32_t pairCount;            /* broadphase pairs of the last step */
    uint32_t stepsLastTick;
    double   stepMs;               /* last step, whole */
    double   broadphaseMs;         /* last step, tree build + pair search */
    uint32_t contactCount;         /* touching (or about to touch) pairs of the last step */
    double   narrowphaseMs;        /* last step, contact points */
    double   solveMs;              /* last step, solver + integration */
    uint32_t sleepingCount;        /* dynamic bodies asleep */
    uint32_t threadCount;          /* threads the step uses */
} VANILLA_PHYSICS_Stats;

/* Profiling (getProfileValue): one value per call, the last module turn (or the last manual step). Times in
   milliseconds. A newer module may know more values: ask getProfileValueCount / getProfileName; unknown read 0. */
typedef enum {
    VANILLA_PHYSICS_PROFILE_TICK_MS = 0,        /* the whole module turn (every step of it) */
    VANILLA_PHYSICS_PROFILE_STEPS,              /* fixed steps run in that turn */
    VANILLA_PHYSICS_PROFILE_STEP_MS,            /* the last step, whole */
    VANILLA_PHYSICS_PROFILE_BROADPHASE_MS,      /* last step: tree build + pair search */
    VANILLA_PHYSICS_PROFILE_NARROWPHASE_MS,     /* last step: contact points */
    VANILLA_PHYSICS_PROFILE_SOLVE_MS,           /* last step: solver + integration */
    VANILLA_PHYSICS_PROFILE_BODIES,             /* every body */
    VANILLA_PHYSICS_PROFILE_STATIC_BODIES,
    VANILLA_PHYSICS_PROFILE_AWAKE_BODIES,       /* dynamic bodies not asleep */
    VANILLA_PHYSICS_PROFILE_SLEEPING_BODIES,
    VANILLA_PHYSICS_PROFILE_PAIRS,              /* broadphase pairs of the last step */
    VANILLA_PHYSICS_PROFILE_CONTACTS,           /* touching pairs of the last step */
    VANILLA_PHYSICS_PROFILE_THREADS,            /* threads the step uses */
    VANILLA_PHYSICS_PROFILE_STEP_INDEX,         /* steps since start */
    VANILLA_PHYSICS_PROFILE_COUNT
} VANILLA_PHYSICS_ProfileValue;

/* Character controller (moveCharacter): a KINEMATIC body (a capsule, usually) that the game walks. It slides along
   walls, climbs steps up to stepHeight and slopes up to maxSlope, sticks to the ground going down (snapDistance),
   rides moving platforms, pushes dynamic bodies (by mass) and weighs on the ones it stands on. Other bodies and
   triggers see it as a moving kinematic body. It walks on meshes too (floor + wall + step seen as separate planes;
   it slides over the seams of flat surfaces). Its own shape cannot be a mesh. Fill settings with
   VANILLA_PHYSICS_characterDefaults. */
typedef struct {
    float up[3];             /* (0, 1, 0) */
    float maxSlope;          /* radians: steeper ground is a wall (0.87 = 50 deg) */
    float stepHeight;        /* metres it steps up without jumping (0.3) */
    float snapDistance;      /* metres it follows the ground down while walking (0.2) */
    float skin;              /* gap it keeps to surfaces (0.01) */
    float mass;              /* kg: how hard it pushes, how much it weighs on what it stands on (80) */
    uint32_t layerMask;      /* what blocks it (all) */
} VANILLA_PHYSICS_CharacterSettings;

/* Kept by the game between calls (zeros at first): moveCharacter reads the ground (platforms) and writes it. */
typedef struct {
    uint32_t grounded;       /* on walkable ground */
    uint32_t hitWall;        /* touched a wall / too steep a slope this call */
    uint32_t hitCeiling;
    BodyID   groundBody;
    uint64_t groundUserData;
    float    groundNormal[3];
    float    groundPoint[3];
    float    groundVelocity[3];   /* the ground's velocity under it (moving platforms) */
    float    velocity[3];         /* how it really moved this call / dt (platform included) */
} VANILLA_PHYSICS_CharacterState;

static inline void VANILLA_PHYSICS_characterDefaults(VANILLA_PHYSICS_CharacterSettings* s) {
    s->up[0] = 0.0f; s->up[1] = 1.0f; s->up[2] = 0.0f;
    s->maxSlope = 0.8727f;
    s->stepHeight = 0.3f;
    s->snapDistance = 0.2f;
    s->skin = 0.01f;
    s->mass = 80.0f;
    s->layerMask = 0xFFFFFFFFu;
}

typedef enum {
    VANILLA_PHYSICS_SUCCESS = 0,

    VANILLA_PHYSICS_ERR_NULL_POINTER,
    VANILLA_PHYSICS_ERR_ALLOC_FAILED,
    VANILLA_PHYSICS_ERR_ALREADY_STARTED,
    VANILLA_PHYSICS_ERR_CAPACITY_REACHED,
    VANILLA_PHYSICS_ERR_DIDNT_START,
    VANILLA_PHYSICS_ERR_INVALID_ARGUMENT,
    VANILLA_PHYSICS_ERR_INVALID_HANDLE
} VANILLA_PHYSICS_RESULT;


/*
 * The module must be TIMED or MANDATORY: ANYCORE runs it only while the main thread waits, so every call below
 * (main thread: behaviours, editor) sees a finished step. Writes take effect from the next step on.
 * Simulation runs in fixed steps (setStepTime); getTransforms interpolates between the last two.
 */
typedef struct {
    /* Returns the VANILLA PHYSICS version. */
    uint32_t (*getVersion) (void);

    /* Triangle meshes for SHAPE_MESH (level geometry). Registered once, shared by every body that names it; the
       module keeps its own copy (welded vertices, a triangle tree), the arrays can be freed after the call.
       positions: xyz per vertex; indices: 3 per triangle (counter-clockwise = front, outward normals).
       destroyMesh fails (INVALID_HANDLE) while a body uses it. */
    VANILLA_PHYSICS_RESULT (*createMesh) (const float* positions, uint32_t vertexCount, const uint32_t* indices, uint32_t triangleCount, uint32_t* outMesh);
    VANILLA_PHYSICS_RESULT (*destroyMesh) (uint32_t mesh);

    /* Convex hulls for SHAPE_CONVEX (the shape a DYNAMIC body can have when box / sphere / capsule do not fit): the
       hull of any point cloud (e.g. a model's vertices, ALREADY SCALED), at most 64 corners (more points: the
       outline is kept), mass properties at uniform density. Shared by every body that names it. Poses / velocities
       of a hull body stay the object's own (the frame the points were given in); linear velocity = that of its
       centre of mass. INVALID_ARGUMENT: fewer than 4 points, flat cloud. destroyConvex fails while a body uses it. */
    VANILLA_PHYSICS_RESULT (*createConvex) (const float* positions, uint32_t pointCount, uint32_t* outConvex);
    VANILLA_PHYSICS_RESULT (*destroyConvex) (uint32_t convex);

    /* Bodies. createBody copies the desc. destroyAllBodies: e.g. on a scene change. */
    VANILLA_PHYSICS_RESULT (*createBody) (const VANILLA_PHYSICS_BodyDesc* desc, BodyID* outBody);
    VANILLA_PHYSICS_RESULT (*destroyBody) (BodyID body);
    VANILLA_PHYSICS_RESULT (*destroyAllBodies) (void);

    /* Teleport (no interpolation from the old pose); NULL keeps that part. Rotation: Euler radians, R = Rx*Ry*Rz. */
    VANILLA_PHYSICS_RESULT (*setBodyTransform) (BodyID body, const float position[3], const float rotation[3]);
    VANILLA_PHYSICS_RESULT (*getBodyTransform) (BodyID body, float position[3], float rotation[3]);

    /* Velocities (not for static bodies); NULL keeps that part. Angular: radians / s around world axes. */
    VANILLA_PHYSICS_RESULT (*setBodyVelocity) (BodyID body, const float linear[3], const float angular[3]);
    VANILLA_PHYSICS_RESULT (*applyImpulse)    (BodyID body, const float impulse[3], const float point[3]);   /* dynamic; point NULL = centre */
    /* Forces on a dynamic body. addForce (N, world point; NULL = centre of mass) / addTorque (N*m): for THIS FRAME.
       Called every frame they act exactly force x step on every step at any frame rate; called once, about force x
       one step (like Unity's AddForce). setConstantForce: every step until changed (NULL = zero; both zero = off); such a
       body never sleeps. */
    VANILLA_PHYSICS_RESULT (*addForce)         (BodyID body, const float force[3], const float point[3]);
    VANILLA_PHYSICS_RESULT (*addTorque)        (BodyID body, const float torque[3]);
    VANILLA_PHYSICS_RESULT (*setConstantForce) (BodyID body, const float force[3], const float torque[3]);
    /* Drag, 1/s, >= 0 (Unity's Drag / Angular Drag; defaults 0 / 0.05). */
    VANILLA_PHYSICS_RESULT (*setBodyDamping)   (BodyID body, float linear, float angular);
    /* VANILLA_PHYSICS_FREEZE_* (dynamic bodies; 0 = free). */
    VANILLA_PHYSICS_RESULT (*setBodyFreeze)    (BodyID body, uint32_t freeze);
    /* Layer collision matrix: layers a and b (0..31) touch or not, contacts and triggers (all on at first; symmetric).
       getLayerCollision: bit b = `layer` touches layer b. Queries keep their own masks. */
    VANILLA_PHYSICS_RESULT (*setLayerCollision) (uint32_t a, uint32_t b, bool collide);
    uint32_t (*getLayerCollision) (uint32_t layer);
    /* Contact events since the last call (every step in between, in order); valid until the next call. Only pairs
       where a body has VANILLA_PHYSICS_BODY_CONTACT_EVENTS (desc flag or setBodyContactEvents). */
    VANILLA_PHYSICS_RESULT (*getContactEvents) (const VANILLA_PHYSICS_ContactEvent** outEvents, uint32_t* outCount);
    /* Bodies touching `body` now (up to capacity; outCount = all), among those pairs. */
    VANILLA_PHYSICS_RESULT (*getBodyContacts) (BodyID body, BodyID* outBodies, uint32_t capacity, uint32_t* outCount);
    VANILLA_PHYSICS_RESULT (*setBodyContactEvents) (BodyID body, bool on);
    /* Joints (see VANILLA_PHYSICS_JointDesc). Setters wake the bodies. */
    VANILLA_PHYSICS_RESULT (*createJoint)  (const VANILLA_PHYSICS_JointDesc* desc, JointID* outJoint);
    VANILLA_PHYSICS_RESULT (*destroyJoint) (JointID joint);
    VANILLA_PHYSICS_RESULT (*setJointMotor)  (JointID joint, float speed, float maxTorque);   /* maxTorque 0: off */
    VANILLA_PHYSICS_RESULT (*setJointLimits) (JointID joint, bool on, float lower, float upper);
    VANILLA_PHYSICS_RESULT (*setJointSpring) (JointID joint, float hertz, float damping);       /* hertz 0: off */
    VANILLA_PHYSICS_RESULT (*setJointLength) (JointID joint, float length);
    VANILLA_PHYSICS_RESULT (*setJointBreak)  (JointID joint, float force, float torque);        /* 0: unbreakable */
    VANILLA_PHYSICS_RESULT (*getJointState)  (JointID joint, VANILLA_PHYSICS_JointState* outState);
    /* Broken joints since the last call (every step in between); valid until the next call. */
    VANILLA_PHYSICS_RESULT (*getJointEvents) (const VANILLA_PHYSICS_JointEvent** outEvents, uint32_t* outCount);
    /* Trigger events since the last call (every step in between, in order). The array stays valid until the next call. */
    VANILLA_PHYSICS_RESULT (*getTriggerEvents) (const VANILLA_PHYSICS_TriggerEvent** outEvents, uint32_t* outCount);
    /* Bodies inside a trigger now (up to capacity; outCount = all of them). */
    VANILLA_PHYSICS_RESULT (*getTriggerOverlaps) (BodyID trigger, BodyID* outBodies, uint32_t capacity, uint32_t* outCount);
    /* Walk a kinematic character: velocity (m/s, gravity included: the game integrates it) for dt seconds. It is
       there at once (no interpolation): the game draws it there. state: kept between calls. */
    VANILLA_PHYSICS_RESULT (*moveCharacter) (BodyID character, const float velocity[3], float dt,
                                             const VANILLA_PHYSICS_CharacterSettings* settings, VANILLA_PHYSICS_CharacterState* state);
    VANILLA_PHYSICS_RESULT (*getBodyVelocity) (BodyID body, float linear[3], float angular[3]);
    VANILLA_PHYSICS_RESULT (*getBodyUserData) (BodyID body, uint64_t* outUserData);

    /* World gravity (default 0, -9.81, 0). */
    VANILLA_PHYSICS_RESULT (*setGravity) (const float gravity[3]);
    void (*getGravity) (float outGravity[3]);

    /* Closest hit along a ray (direction need not be unit length). Rays starting inside a shape ignore it.
       layerMask: bit n = layer n (VANILLA_PHYSICS_ALL_LAYERS). */
    bool (*raycast) (const float origin[3], const float direction[3], float maxDistance, uint32_t layerMask, VANILLA_PHYSICS_RayHit* outHit);

    /* Bodies touching a shape (rotation NULL = none). Fills up to capacity; outCount = all found (may exceed it). */
    VANILLA_PHYSICS_RESULT (*overlap) (const VANILLA_PHYSICS_Shape* shape, const float position[3], const float rotation[3], uint32_t layerMask, BodyID* outBodies, uint32_t capacity, uint32_t* outCount);

    /* Every hit along a ray, sorted by distance (ties: lower body slot). Fills the closest up to capacity; outCount =
       all of them (may exceed it). */
    VANILLA_PHYSICS_RESULT (*raycastAll) (const float origin[3], const float direction[3], float maxDistance, uint32_t layerMask, VANILLA_PHYSICS_RayHit* outHits, uint32_t capacity, uint32_t* outCount);

    /* A shape (sphere / box / capsule / convex; not mesh) moved from position along direction (need not be unit
       length; zero = only where it is) up to maxDistance, without turning (rotation NULL = none). The first body it
       touches: every shape type, mesh included; triggers skipped. A body it already touches at the start is a hit at
       distance 0. ignore: a body to skip (the caster's own; generation 0 = none). Deterministic. */
    bool (*shapecast) (const VANILLA_PHYSICS_Shape* shape, const float position[3], const float rotation[3], const float direction[3], float maxDistance, uint32_t layerMask, BodyID ignore, VANILLA_PHYSICS_ShapeHit* outHit);
    /* Every body it touches on the way (each at its first touch), sorted by distance (ties: lower body slot); the
       closest up to capacity, outCount = all of them. */
    VANILLA_PHYSICS_RESULT (*shapecastAll) (const VANILLA_PHYSICS_Shape* shape, const float position[3], const float rotation[3], const float direction[3], float maxDistance, uint32_t layerMask, BodyID ignore, VANILLA_PHYSICS_ShapeHit* outHits, uint32_t capacity, uint32_t* outCount);

    /* Where every non-static body should be drawn this frame (interpolated); the game moves what userData names.
       The array is the module's, valid until the next call. Uses the module's worker threads: call it between
       steps from one thread at a time (like the rest of the API). */
    VANILLA_PHYSICS_RESULT (*getTransforms) (const VANILLA_PHYSICS_BodyTransform** outTransforms, uint32_t* outCount);

    void     (*getStats) (VANILLA_PHYSICS_Stats* outStats);
    /* Profiling (see VANILLA_PHYSICS_ProfileValue): always measured, no switch. Optional (NULL). */
    double      (*getProfileValue) (uint32_t value);
    const char* (*getProfileName) (uint32_t value);
    uint32_t    (*getProfileValueCount) (void);
    uint64_t (*getStepIndex) (void);
    float    (*getAlpha) (void);
    /* Manual stepping (lockstep networking, replays): setManualStep(1) and loop() no longer steps; the game calls
       step() once per simulation tick and setAlpha(0..1) for drawing in between. getStateHash: a bit-exact
       fingerprint of every body (same calls in the same order = same hash on any machine) for desync checks. */
    VANILLA_PHYSICS_RESULT (*setManualStep) (uint32_t on);
    uint32_t (*getManualStep) (void);
    VANILLA_PHYSICS_RESULT (*step) (void);
    void     (*setAlpha) (float alpha);
    VANILLA_PHYSICS_RESULT (*getStateHash) (uint64_t* outHash);

    /* Settings. setStepTime / setBodyLimit before start (defaults 1/60 s, 1M bodies: memory is reserved, used
       only as bodies come). setMaxSubsteps (default 4): most steps per module run, the rest of a hitch is dropped. */
    VANILLA_PHYSICS_RESULT (*setStepTime) (double seconds);
    VANILLA_PHYSICS_RESULT (*setMaxSubsteps) (uint32_t substeps);
    VANILLA_PHYSICS_RESULT (*setBodyLimit) (uint32_t limit);
    VANILLA_PHYSICS_RESULT (*setThreadCount) (uint32_t threads);   /* before start; 0 = auto (half the CPUs, max 8), 1 = single; same results for any count */
    /* Contact solver lanes: before start; 0 = auto (AVX2: 8, else SSE2: 4; non-x86: 1), or 1 / 4 / 8 (8 without
       AVX2 falls back to 4). Same results for any width. getSimdWidth: the one in use (after start). */
    VANILLA_PHYSICS_RESULT (*setSimdWidth) (uint32_t width);
    uint32_t (*getSimdWidth) (void);
} VANILLA_PHYSICS_Wrapper;

static inline bool VANILLA_PHYSICS_Wrapper_init(VANILLA_PHYSICS_Wrapper* w, void* libHandle) {
    if (!w || !libHandle) { return false; }

    *w = (VANILLA_PHYSICS_Wrapper){0};

    VANILLA_DLSYM(libHandle, "VANILLA_getVersion", w->getVersion);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_createMesh", w->createMesh);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_destroyMesh", w->destroyMesh);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_createConvex", w->createConvex);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_destroyConvex", w->destroyConvex);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_createBody", w->createBody);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_destroyBody", w->destroyBody);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_destroyAllBodies", w->destroyAllBodies);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_setBodyTransform", w->setBodyTransform);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_getBodyTransform", w->getBodyTransform);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_setBodyVelocity", w->setBodyVelocity);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_applyImpulse", w->applyImpulse);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_addForce", w->addForce);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_addTorque", w->addTorque);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_setConstantForce", w->setConstantForce);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_setBodyDamping", w->setBodyDamping);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_setBodyFreeze", w->setBodyFreeze);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_setLayerCollision", w->setLayerCollision);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_getLayerCollision", w->getLayerCollision);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_getContactEvents", w->getContactEvents);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_getBodyContacts", w->getBodyContacts);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_setBodyContactEvents", w->setBodyContactEvents);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_createJoint", w->createJoint);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_destroyJoint", w->destroyJoint);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_setJointMotor", w->setJointMotor);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_setJointLimits", w->setJointLimits);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_setJointSpring", w->setJointSpring);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_setJointLength", w->setJointLength);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_setJointBreak", w->setJointBreak);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_getJointState", w->getJointState);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_getJointEvents", w->getJointEvents);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_getTriggerEvents", w->getTriggerEvents);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_getTriggerOverlaps", w->getTriggerOverlaps);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_moveCharacter", w->moveCharacter);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_getBodyVelocity", w->getBodyVelocity);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_getBodyUserData", w->getBodyUserData);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_setGravity", w->setGravity);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_getGravity", w->getGravity);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_raycast", w->raycast);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_overlap", w->overlap);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_raycastAll", w->raycastAll);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_shapecast", w->shapecast);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_shapecastAll", w->shapecastAll);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_getTransforms", w->getTransforms);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_getStats", w->getStats);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_getProfileValue", w->getProfileValue);           /* optional */
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_getProfileName", w->getProfileName);             /* optional */
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_getProfileValueCount", w->getProfileValueCount); /* optional */
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_getStepIndex", w->getStepIndex);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_getAlpha", w->getAlpha);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_setManualStep", w->setManualStep);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_getManualStep", w->getManualStep);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_step", w->step);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_setAlpha", w->setAlpha);
    VANILLA_DLSYM(libHandle, "VANILLA_PHYSICS_getStateHash", w->getStateHash);
    VANILLA_DLSYM(libHandle, "VANILLA_setStepTime", w->setStepTime);
    VANILLA_DLSYM(libHandle, "VANILLA_setMaxSubsteps", w->setMaxSubsteps);
    VANILLA_DLSYM(libHandle, "VANILLA_setBodyLimit", w->setBodyLimit);
    VANILLA_DLSYM(libHandle, "VANILLA_setThreadCount", w->setThreadCount);
    VANILLA_DLSYM(libHandle, "VANILLA_setSimdWidth", w->setSimdWidth);
    VANILLA_DLSYM(libHandle, "VANILLA_getSimdWidth", w->getSimdWidth);

    return
        w->getVersion != NULL &&
        w->createMesh != NULL &&
        w->destroyMesh != NULL &&
        w->createConvex != NULL &&
        w->destroyConvex != NULL &&
        w->createBody != NULL &&
        w->destroyBody != NULL &&
        w->destroyAllBodies != NULL &&
        w->setBodyTransform != NULL &&
        w->getBodyTransform != NULL &&
        w->setBodyVelocity != NULL &&
        w->applyImpulse != NULL &&
        w->addForce != NULL &&
        w->addTorque != NULL &&
        w->setConstantForce != NULL &&
        w->setBodyDamping != NULL &&
        w->setBodyFreeze != NULL &&
        w->setLayerCollision != NULL &&
        w->getLayerCollision != NULL &&
        w->getContactEvents != NULL &&
        w->getBodyContacts != NULL &&
        w->setBodyContactEvents != NULL &&
        w->createJoint != NULL &&
        w->destroyJoint != NULL &&
        w->setJointMotor != NULL &&
        w->setJointLimits != NULL &&
        w->setJointSpring != NULL &&
        w->setJointLength != NULL &&
        w->setJointBreak != NULL &&
        w->getJointState != NULL &&
        w->getJointEvents != NULL &&
        w->getTriggerEvents != NULL &&
        w->getTriggerOverlaps != NULL &&
        w->moveCharacter != NULL &&
        w->getBodyVelocity != NULL &&
        w->getBodyUserData != NULL &&
        w->setGravity != NULL &&
        w->getGravity != NULL &&
        w->raycast != NULL &&
        w->overlap != NULL &&
        w->raycastAll != NULL &&
        w->shapecast != NULL &&
        w->shapecastAll != NULL &&
        w->getTransforms != NULL &&
        w->getStats != NULL &&
        w->getStepIndex != NULL &&
        w->getAlpha != NULL &&
        w->setManualStep != NULL &&
        w->getManualStep != NULL &&
        w->step != NULL &&
        w->setAlpha != NULL &&
        w->getStateHash != NULL &&
        w->setStepTime != NULL &&
        w->setMaxSubsteps != NULL &&
        w->setBodyLimit != NULL &&
        w->setThreadCount != NULL &&
        w->setSimdWidth != NULL &&
        w->getSimdWidth != NULL;
}

static inline void VANILLA_PHYSICS_injectWrapper(VANILLA_PHYSICS_Wrapper* w, void* behaviourHandle) {
    if (!w || !behaviourHandle) { return; }
    void (*injectWrapper) (VANILLA_PHYSICS_Wrapper*) = NULL;
    VANILLA_DLSYM(behaviourHandle, "injectVANILLAPHYSICSWrapper", injectWrapper);
    if (injectWrapper) { injectWrapper(w); }
}

#endif /* VANILLA_PHYSICS_WRAPPER_H */
