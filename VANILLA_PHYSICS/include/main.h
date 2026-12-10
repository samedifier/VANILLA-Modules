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

#ifndef MAIN_H
#define MAIN_H

#include <stdbool.h>
#include <stdint.h>

#include "configuration.h"
#include "primitives.h"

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
#define VANILLA_PHYSICS_BODY_DAMPING    (1u << 3)   /* linearDamping / angularDamping as given (else 0 / ANGULAR_DAMPING) */
#define VANILLA_PHYSICS_BODY_CONTACT_EVENTS (1u << 4) /* its contacts are reported (getContactEvents / getBodyContacts) */
#define VANILLA_PHYSICS_BODY_BULLET     (1u << 5)   /* fast body: its continuous check also covers other dynamic bodies
                                                       (every dynamic body has it against static / kinematic ones) */
#define VANILLA_PHYSICS_ALL_LAYERS      0xFFFFFFFFu

/* Freeze (BodyDesc.freeze, setBodyFreeze): a dynamic body does not move along / turn about these WORLD axes. Rotation
   is locked exactly (the locked axes leave its inverse inertia); position by dropping that part of its velocity. */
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

/* Forces (dynamic bodies):
   - addForce / addTorque: for THIS FRAME. The force acts over the real time the simulation has not stepped yet (and no
     earlier force covers), spread over the steps that cover it. Called every frame it acts exactly force x step on
     every step at any frame rate; called once it gives about force x one step (like Unity's AddForce).
   - setConstantForce: applied every step until changed (zeros = off). Such a body does not sleep. */

/* Layer collision matrix (setLayerCollision): which layers' bodies touch (contacts AND triggers). All on at first.
   Queries keep their own masks; a character's settings.layerMask says what blocks it. */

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
   they are closer than CONTACT_SLOP (a speculative point alone is not a touch); once touching, they stay touching
   until CONTACT_HOLD apart (hysteresis: no BEGIN / END chatter from mm rocking). Pairs resting asleep stay touching;
   a destroyed body gets an END. One event per pair and step (a mesh pair: its strongest part). Character controllers
   (moveCharacter) are not contacts. a.slot < b.slot. */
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
 * Threading: the module is TIMED or MANDATORY. ANYCORE runs the behaviours first, then signals the module
 * thread and WAITS until it is done. So API calls (main thread) and loop (module thread) never overlap:
 * queries read the last step's state directly, no locks.
 *
 * Time: loop() adds the stream's real elapsed time to an accumulator and runs fixed steps of stepTime
 * (at most maxSubsteps per run; the rest is dropped so a long hitch cannot spiral). What is left over is
 * VANILLA_PHYSICS_getAlpha() for interpolating between the last two steps.
 */
#define VANILLA_PHYSICS_STEP_DEFAULT     (1.0 / 60.0)
#define VANILLA_PHYSICS_SUBSTEPS_DEFAULT 4

/* Solver (Box2D v3 "soft step"): every step runs SOLVER_SUBSTEPS substeps, each = integrate velocities, warm start,
   solve (soft contacts push out overlap), integrate positions, relax (no push-out). Then restitution. */
#define VANILLA_PHYSICS_SOLVER_SUBSTEPS   4
#define VANILLA_PHYSICS_SPECULATIVE       0.02f   /* m: contact points are made this far before touching (+ approach speed * step) */
#define VANILLA_PHYSICS_AABB_MARGIN       0.05f   /* m: moving bodies' tree boxes (+ velocity * step) */
#define VANILLA_PHYSICS_CONTACT_HERTZ     30.0f   /* contact stiffness */
#define VANILLA_PHYSICS_CONTACT_DAMPING   10.0f   /* damping ratio */
#define VANILLA_PHYSICS_PUSHOUT_MAX       3.0f    /* m/s: overlap is pushed out at most this fast */
#define VANILLA_PHYSICS_RESTITUTION_SPEED 1.0f    /* m/s: slower impacts do not bounce */
#define VANILLA_PHYSICS_CONTACT_SLOP      0.005f  /* m: closer than this counts as touching (contact events) */
#define VANILLA_PHYSICS_CONTACT_HOLD      0.015f  /* m: a touching pair stays touching until this far apart (no BEGIN /
                                                     END chatter while a body rocks or slides over bumps) */
#define VANILLA_PHYSICS_ANGULAR_DAMPING   0.05f   /* default angularDamping (1/s) */
#define VANILLA_PHYSICS_ROLLING           0.05f   /* rolling resistance (x the round shape's radius): balls stop rolling */

/* Sleeping: touching dynamic bodies form an island; when every body of it stays slower than these for
   TIME_TO_SLEEP, the island sleeps (no integration, no solving, its own tree). Anything that moves it wakes it. */
#define VANILLA_PHYSICS_SLEEP_LINEAR      0.05f   /* m/s */
#define VANILLA_PHYSICS_SLEEP_ANGULAR     0.035f  /* rad/s (2 degrees) */
#define VANILLA_PHYSICS_TIME_TO_SLEEP     0.5f    /* s */

extern uint32_t ANYCOREBuildID;
extern ANYCORE_Stream* stream;
extern bool didstart;

#define VANILLA_PHYSICS_BODY_LIMIT_DEFAULT (1u << 20)   /* memory is reserved, pages are used only as bodies come */
#define VANILLA_PHYSICS_BODY_LIMIT_MAX     (1u << 24)

extern double   stepTime;
extern uint32_t maxSubsteps;
extern uint32_t bodyLimit;
extern uint32_t threadCount;

#endif // MAIN_H
