/*
 * VANILLA Modules
 * Copyright (C) 2026 Samed
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License, version 2 only,
 * as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 *
 * See the LICENSE file for the full license text.
 */

/* Joints: the API (included by vanilla_physics.c after the body API). The solver part is phys_joint.inc. */

#define JOINT_PI 3.14159265f

static bool jointResolve(JointID id, uint32_t* out) {
    if (id.generation == 0 || id.slot >= jointHigh || !joints[id.slot].alive || joints[id.slot].gen != id.generation) { return false; }
    *out = id.slot;
    return true;
}

static void jointWake(const Joint* J) {
    wakeBody(slotDense[J->a.slot]);
    if (!jointWorldB(J)) { wakeBody(slotDense[J->b.slot]); }
}

static bool finiteF(float v) { return isfinite(v); }

/* HINGE angles / speeds: the API speaks of A (the joint's own body) turning relative to B, right hand about the
   axis; the solver of B relative to A: negated here, the limits swapped. */
static void hingeSetLimits(Joint* J, float lower, float upper) { J->lower = -upper; J->upper = -lower; }

VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_createJoint(const VANILLA_PHYSICS_JointDesc* desc, JointID* outJoint) {
    REQUIRE_STARTED();
    if (!desc || !outJoint) { return VANILLA_PHYSICS_ERR_NULL_POINTER; }
    *outJoint = (JointID){ 0, 0 };
    if (desc->type > VANILLA_PHYSICS_JOINT_DISTANCE) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    uint32_t ia, ib = 0;
    const bool world = desc->bodyB.generation == 0;
    if (!resolve(desc->bodyA, &ia) || (!world && !resolve(desc->bodyB, &ib))) { return VANILLA_PHYSICS_ERR_INVALID_HANDLE; }
    if (!world && desc->bodyA.slot == desc->bodyB.slot) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    if (dType[ia] != VANILLA_PHYSICS_BODY_DYNAMIC && (world || dType[ib] != VANILLA_PHYSICS_BODY_DYNAMIC)) {
        return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT;   /* nothing it could move */
    }
    if (!finite3(desc->anchor) || !finite3(desc->anchorB) || !finite3(desc->axis)) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    const float values[] = { desc->lower, desc->upper, desc->motorSpeed, desc->maxMotorTorque, desc->length,
                             desc->springHertz, desc->springDamping, desc->breakForce, desc->breakTorque };
    for (uint32_t k = 0; k < sizeof(values) / sizeof(values[0]); k++) { if (!finiteF(values[k])) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; } }
    if (desc->maxMotorTorque < 0.0f || desc->springHertz < 0.0f || desc->springDamping < 0.0f || desc->breakForce < 0.0f || desc->breakTorque < 0.0f) {
        return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT;
    }
    const V3 axis = v3FromArray(desc->axis);
    if (desc->type == VANILLA_PHYSICS_JOINT_HINGE && v3Len2(axis) < 1e-12f) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    if (desc->flags & VANILLA_PHYSICS_JOINT_LIMIT) {
        if (desc->lower > desc->upper) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
        if (desc->type == VANILLA_PHYSICS_JOINT_HINGE && (desc->lower < -JOINT_PI - 1e-4f || desc->upper > JOINT_PI + 1e-4f)) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
        if (desc->type == VANILLA_PHYSICS_JOINT_DISTANCE && desc->lower < 0.0f) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    }

    uint32_t j;
    if (jointFreeHead != NO_JOINT) {
        j = jointFreeHead;
        jointFreeHead = joints[j].nextA;
    } else {
        if (jointHigh == jointCapacity) {
            const uint32_t cap = jointCapacity ? jointCapacity * 2 : 64;
            Joint* grown = realloc(joints, (size_t)cap * sizeof(Joint));
            if (!grown) { return VANILLA_PHYSICS_ERR_ALLOC_FAILED; }
            joints = grown;
            jointCapacity = cap;
        }
        j = jointHigh++;
        joints[j].gen = 1;
    }
    Joint* J = &joints[j];
    const uint16_t gen = J->gen;
    memset(J, 0, sizeof(*J));
    J->gen = gen;
    J->alive = true;
    J->type = desc->type;
    J->flags = desc->flags;
    J->a = desc->bodyA;
    J->b = world ? (BodyID){ NO_JOINT_BODY, 0 } : desc->bodyB;

    const V3 pA = dPos[ia], pB = world ? v3(0.0f, 0.0f, 0.0f) : dPos[ib];
    const Q4 qA = dRot[ia], qB = world ? q4Identity() : dRot[ib];
    const V3 anchor = v3FromArray(desc->anchor);
    const V3 anchorB = desc->type == VANILLA_PHYSICS_JOINT_DISTANCE ? v3FromArray(desc->anchorB) : anchor;
    J->localA = q4RotateInv(qA, v3Sub(anchor, pA));
    J->localB = world ? anchorB : q4RotateInv(qB, v3Sub(anchorB, pB));
    const V3 n = desc->type == VANILLA_PHYSICS_JOINT_HINGE ? v3Normalize(axis) : v3(0.0f, 1.0f, 0.0f);
    J->axisA = q4RotateInv(qA, n);
    J->axisB = q4RotateInv(qB, n);
    J->rel = q4Mul(q4Conj(qA), qB);
    J->lower = desc->lower;
    J->upper = desc->upper;
    if (desc->type == VANILLA_PHYSICS_JOINT_HINGE) { hingeSetLimits(J, desc->lower, desc->upper); }
    J->motorSpeed = desc->type == VANILLA_PHYSICS_JOINT_HINGE ? -desc->motorSpeed : desc->motorSpeed;
    J->maxMotorTorque = desc->maxMotorTorque;
    J->length = desc->length > 0.0f ? desc->length : v3Len(v3Sub(anchorB, anchor));
    J->hertz = desc->springHertz;
    J->damping = desc->springDamping;
    J->breakForce = desc->breakForce;
    J->breakTorque = desc->breakTorque;
    J->user = desc->userData;

    J->nextA = sJointHead[J->a.slot];
    sJointHead[J->a.slot] = j;
    J->nextB = NO_JOINT;
    if (!world) { J->nextB = sJointHead[J->b.slot]; sJointHead[J->b.slot] = j; }
    jointLive++;
    jointWake(J);
    *outJoint = (JointID){ j, gen };
    return VANILLA_PHYSICS_SUCCESS;
}

VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_destroyJoint(JointID joint) {
    REQUIRE_STARTED();
    uint32_t j;
    if (!jointResolve(joint, &j)) { return VANILLA_PHYSICS_ERR_INVALID_HANDLE; }
    jointWake(&joints[j]);   /* what it held may fall now */
    jointFree(j);
    return VANILLA_PHYSICS_SUCCESS;
}

/* HINGE: turn B relative to A at `speed` rad/s with at most maxTorque N*m (0: motor off). */
VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_setJointMotor(JointID joint, float speed, float maxTorque) {
    REQUIRE_STARTED();
    uint32_t j;
    if (!jointResolve(joint, &j)) { return VANILLA_PHYSICS_ERR_INVALID_HANDLE; }
    Joint* J = &joints[j];
    if (J->type != VANILLA_PHYSICS_JOINT_HINGE || !finiteF(speed) || !finiteF(maxTorque) || maxTorque < 0.0f) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    J->motorSpeed = -speed;
    J->maxMotorTorque = maxTorque;
    J->flags = maxTorque > 0.0f ? (J->flags | VANILLA_PHYSICS_JOINT_MOTOR) : (J->flags & ~VANILLA_PHYSICS_JOINT_MOTOR);
    jointWake(J);
    return VANILLA_PHYSICS_SUCCESS;
}

/* HINGE: angle range (radians, [-pi, pi]); DISTANCE: length range (m). */
VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_setJointLimits(JointID joint, bool on, float lower, float upper) {
    REQUIRE_STARTED();
    uint32_t j;
    if (!jointResolve(joint, &j)) { return VANILLA_PHYSICS_ERR_INVALID_HANDLE; }
    Joint* J = &joints[j];
    if (J->type != VANILLA_PHYSICS_JOINT_HINGE && J->type != VANILLA_PHYSICS_JOINT_DISTANCE) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    if (on) {
        if (!finiteF(lower) || !finiteF(upper) || lower > upper) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
        if (J->type == VANILLA_PHYSICS_JOINT_HINGE && (lower < -JOINT_PI - 1e-4f || upper > JOINT_PI + 1e-4f)) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
        if (J->type == VANILLA_PHYSICS_JOINT_DISTANCE && lower < 0.0f) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
        J->lower = lower;
        J->upper = upper;
        if (J->type == VANILLA_PHYSICS_JOINT_HINGE) { hingeSetLimits(J, lower, upper); }
        J->flags |= VANILLA_PHYSICS_JOINT_LIMIT;
    } else {
        J->flags &= ~VANILLA_PHYSICS_JOINT_LIMIT;
    }
    jointWake(J);
    return VANILLA_PHYSICS_SUCCESS;
}

/* DISTANCE: spring to its length (hertz 0: off -> a rod, or a rope with limits). */
VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_setJointSpring(JointID joint, float hertz, float damping) {
    REQUIRE_STARTED();
    uint32_t j;
    if (!jointResolve(joint, &j)) { return VANILLA_PHYSICS_ERR_INVALID_HANDLE; }
    Joint* J = &joints[j];
    if (J->type != VANILLA_PHYSICS_JOINT_DISTANCE || !finiteF(hertz) || !finiteF(damping) || hertz < 0.0f || damping < 0.0f) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    J->hertz = hertz;
    J->damping = damping;
    J->flags = hertz > 0.0f ? (J->flags | VANILLA_PHYSICS_JOINT_SPRING) : (J->flags & ~VANILLA_PHYSICS_JOINT_SPRING);
    jointWake(J);
    return VANILLA_PHYSICS_SUCCESS;
}

/* DISTANCE: rest length (m, > 0). */
VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_setJointLength(JointID joint, float length) {
    REQUIRE_STARTED();
    uint32_t j;
    if (!jointResolve(joint, &j)) { return VANILLA_PHYSICS_ERR_INVALID_HANDLE; }
    Joint* J = &joints[j];
    if (J->type != VANILLA_PHYSICS_JOINT_DISTANCE || !finiteF(length) || length <= 0.0f) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    J->length = length;
    jointWake(J);
    return VANILLA_PHYSICS_SUCCESS;
}

/* N / N*m it may hold before it breaks (0: unbreakable). */
VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_setJointBreak(JointID joint, float force, float torque) {
    REQUIRE_STARTED();
    uint32_t j;
    if (!jointResolve(joint, &j)) { return VANILLA_PHYSICS_ERR_INVALID_HANDLE; }
    if (!finiteF(force) || !finiteF(torque) || force < 0.0f || torque < 0.0f) { return VANILLA_PHYSICS_ERR_INVALID_ARGUMENT; }
    joints[j].breakForce = force;
    joints[j].breakTorque = torque;
    return VANILLA_PHYSICS_SUCCESS;
}

VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_getJointState(JointID joint, VANILLA_PHYSICS_JointState* outState) {
    REQUIRE_STARTED();
    if (!outState) { return VANILLA_PHYSICS_ERR_NULL_POINTER; }
    memset(outState, 0, sizeof(*outState));
    uint32_t j;
    if (!jointResolve(joint, &j)) { return VANILLA_PHYSICS_ERR_INVALID_HANDLE; }
    const Joint* J = &joints[j];
    const uint32_t ia = slotDense[J->a.slot];
    const bool world = jointWorldB(J);
    const uint32_t ib = world ? 0 : slotDense[J->b.slot];
    const Q4 qA = dRot[ia], qB = world ? q4Identity() : dRot[ib];
    if (J->type == VANILLA_PHYSICS_JOINT_HINGE) { outState->angle = -hingeAngle(J, qA, qB); }   /* A relative to B */
    const V3 wa = v3Add(dPos[ia], q4Rotate(qA, J->localA));
    const V3 wb = world ? J->localB : v3Add(dPos[ib], q4Rotate(qB, J->localB));
    outState->length = v3Len(v3Sub(wb, wa));
    outState->force = J->lastForce;
    outState->torque = J->lastTorque;
    return VANILLA_PHYSICS_SUCCESS;
}

/* Broken joints since the last call (every step in between); valid until the next call. */
VANILLA_EXPORT VANILLA_PHYSICS_RESULT VANILLA_PHYSICS_getJointEvents(const VANILLA_PHYSICS_JointEvent** outEvents, uint32_t* outCount) {
    REQUIRE_STARTED();
    if (!outEvents || !outCount) { return VANILLA_PHYSICS_ERR_NULL_POINTER; }
    VANILLA_PHYSICS_JointEvent* t = jointEventsOut; jointEventsOut = jointEvents; jointEvents = t;
    const uint32_t c = jointEventOutCapacity; jointEventOutCapacity = jointEventCapacity; jointEventCapacity = c;
    *outEvents = jointEventsOut;
    *outCount = jointEventCount;
    jointEventCount = 0;
    return VANILLA_PHYSICS_SUCCESS;
}
