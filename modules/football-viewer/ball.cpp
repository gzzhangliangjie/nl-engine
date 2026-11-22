// game/ball.cpp — FOOT G1：Ball 移植实现。
// 溯源：vi3itor/GameplayFootball src/onthepitch/ball.cpp（行号见注释）。
// CalculatePrediction 为逐行移植：公式、运算顺序、10ms 步长、predictions 写入节奏
// 全部保持上游语义；差异仅两点——①渲染/引擎节点剥离 ②音频走钩子。

#include "game/ball.hpp"

#include <algorithm>
#include <cstdio>

namespace gpf {

Ball::Ball(const BallConstants &constants) : c(constants) {
    ballTouchesNet = false;
}

// ball.cpp:91-101 逐字（TriggerBallTouchSound 的 gain 公式并入钩子，GPF 语义）
void Ball::Touch(const V3 &target) {
    if (positionBuffer.coords[2] < 0.11f) positionBuffer.coords[2] = 0.11f;
    SetMomentum(target);
    if (onKickSound) {
        float velo = momentum.GetLength();
        float gain = std::pow(clamp(velo, 4.0f, 40.0f) / 40.0f, 0.7f);  // TriggerBallTouchSound 语义
        onKickSound(gain);
    }
}

// ball.cpp:105-111 逐字
void Ball::SetPosition(const V3 &target) {
    positionBuffer.Set(target);
    momentum.Set(0);
    // SetRotation(0,0,0,1.0)：四元数向单位元收敛 90%——等价直接置单位元（同上游效果）
    rotation_ms = Quat(0, 0, 0, 1);
    orientationBuffer = Quat(0, 0, 0, 1);
}

// ball.cpp:114-117 逐字
void Ball::SetMomentum(const V3 &target) {
    momentum.Set(target);
    CalculatePrediction(false);
}

// oracle 同款成员直灌（测试场景用；比赛内走 Touch/被踢逻辑）
void Ball::SetRotationAngles(radian x, radian y, radian z) {
    rotation_ms.SetAngles(x, y, z);
    orientationBuffer.SetAngles(x, y, z);
}

// ball.cpp:137-537 逐行移植
BallSpatialInfo Ball::CalculatePrediction(bool inGoal) {
    V3 newMomentum;
    Quat newRotation_ms;

    // fill predictions

    V3 nextPos = positionBuffer;
    Quat nextOrientation = orientationBuffer;
    V3 momentumPredict = momentum;
    Quat rotationPredict_ms = rotation_ms;

    predictions[0] = nextPos;

    bool drag_enabled = true;
    bool groundFriction_enabled = true;
    bool woodwork_enabled = true;
    bool netting_enabled = true;
    bool groundRotationEffects_enabled = true;
    bool swerve_enabled = true;

    float timeStep = 0.01f; // seconds
    bool autoDegrade_timeStep = false;

    bool firstTime = true;

    ballTouchesNet = false;

    for (unsigned int predictTime_ms = int(timeStep * 1000.0f); predictTime_ms < ballPredictionSize_ms; predictTime_ms += int(timeStep * 1000.0f)) {

        float frictionFactor = 0.0f;

        // gravity

        // vz = vz0 + g * t
        momentumPredict.coords[2] = momentumPredict.coords[2] + c.gravity * timeStep;

        // air resistance

        float momentumVelo = momentumPredict.GetLength();
        float momentumVeloDragged =
            momentumVelo - c.drag * std::pow(momentumVelo, 2.0f) * timeStep;
        if (drag_enabled) momentumPredict = momentumPredict.GetNormalized(0) * momentumVeloDragged;

        float ballBottom = nextPos.coords[2] - 0.11f;
        float grassInfluenceBias = clamp(1.0f - (ballBottom / c.grassHeight), 0.0f, 1.0f); // 0 == no friction, 1 == all friction
        grassInfluenceBias = std::pow(grassInfluenceBias, 0.7f);  // at half grass height, there's already a bigger amount of friction than 50%

        // bounce

        if (nextPos.coords[2] < 0.11f) {
            if (momentumPredict.coords[2] < 0.0f) {
                frictionFactor = NormalizedClamp(-momentumPredict.coords[2] - 0.5f, 0.0f, 12.0f); // slammed into the ground -> more friction
                momentumPredict.coords[2] = -momentumPredict.coords[2] * c.bounce;
                momentumPredict.coords[2] = std::max(momentumPredict.coords[2] - c.linearBounce, 0.0f); // linear bounce
            }

            nextPos.coords[2] = 0.11f;
        }

        // ground friction

        if (nextPos.coords[2] < 0.11f + c.grassHeight && groundFriction_enabled) {
            float adaptedFriction = (c.friction * grassInfluenceBias);

            // v(t) = v(0) * (k ^ t)

            V3 xy = momentumPredict.Get2D();
            float velo = xy.GetLength();

            float newVelo = velo - adaptedFriction * std::pow(velo, 2.0f) * timeStep;

            // linear friction
            newVelo = clamp(newVelo - (c.linearFriction * grassInfluenceBias * timeStep), 0.0f, 100000.0f);

            xy.Normalize(V3(0));
            xy *= newVelo;
            momentumPredict.coords[0] = xy.coords[0];
            momentumPredict.coords[1] = xy.coords[1];
        }

        float netAbsorbInv = 0.95f;
        float powFactor = 2.6f;
        float powerFac = 1.8f; // lol varnames
        float postAbsorbInv = 0.8f;
        float ballRadius = 0.11f;
        float postRadius = 0.07f;

        netAbsorbInv = std::pow(netAbsorbInv, timeStep * 100.0f);

        // woodwork

        if (firstTime && woodwork_enabled) {

            bool woodwork = false;

            // posts

            if (nextPos.coords[2] < goalHeight + ballRadius + postRadius && (nextPos.Get2D().GetAbsolute() - V3(pitchHalfW, goalHalfWidth, 0)).GetLength() < ballRadius + postRadius) {
                V3 normal;

                if (nextPos.coords[0] < 0) {
                    // left side of pitch
                    if (nextPos.coords[1] < 0) {
                        normal = (nextPos.Get2D() - V3(-pitchHalfW, -goalHalfWidth, 0)).GetNormalized(V3(1, 0, 0));
                        float nextPosZ = nextPos.coords[2];
                        nextPos = V3(-pitchHalfW, -goalHalfWidth, 0) + normal * (postRadius + ballRadius);
                        nextPos.coords[2] = nextPosZ;
                        woodwork = true;
                    } else {
                        normal = (nextPos.Get2D() - V3(-pitchHalfW, goalHalfWidth, 0)).GetNormalized(V3(1, 0, 0));
                        float nextPosZ = nextPos.coords[2];
                        nextPos = V3(-pitchHalfW, goalHalfWidth, 0) + normal * (postRadius + ballRadius);
                        nextPos.coords[2] = nextPosZ;
                        woodwork = true;
                    }
                } else {
                    if (nextPos.coords[1] < 0) {
                        normal = (nextPos.Get2D() - V3(pitchHalfW, -goalHalfWidth, 0)).GetNormalized(V3(-1, 0, 0));
                        float nextPosZ = nextPos.coords[2];
                        nextPos = V3(pitchHalfW, -goalHalfWidth, 0) + normal * (postRadius + ballRadius);
                        nextPos.coords[2] = nextPosZ;
                        woodwork = true;
                    } else {
                        normal = (nextPos.Get2D() - V3(pitchHalfW, goalHalfWidth, 0)).GetNormalized(V3(-1, 0, 0));
                        float nextPosZ = nextPos.coords[2];
                        nextPos = V3(pitchHalfW, goalHalfWidth, 0) + normal * (postRadius + ballRadius);
                        nextPos.coords[2] = nextPosZ;
                        woodwork = true;
                    }
                }

                momentumPredict = (momentumPredict.Get2D().GetNormalized(normal) + (normal * 1.1f)).GetNormalized() * momentumPredict.Get2D().GetLength() * postAbsorbInv + (V3(0, 0, 1) * momentumPredict.coords[2]);
            }

            // crossbar

            V3 nextPosXZ = nextPos * V3(1, 0, 1);
            if ((nextPosXZ.GetAbsolute() - V3(pitchHalfW, 0, goalHeight)).GetLength() < ballRadius + postRadius &&
                std::fabs(nextPos.coords[1]) < goalHalfWidth + ballRadius + postRadius) {
                V3 normal;

                if (nextPos.coords[0] < 0) {
                    // left side of pitch
                    normal = (nextPosXZ - V3(-pitchHalfW, 0, goalHeight)).GetNormalized(V3(0, 0, 1));
                    float nextPosY = nextPos.coords[1];
                    nextPos = V3(-pitchHalfW, 0, goalHeight) + normal * (postRadius + ballRadius);
                    nextPos.coords[1] = nextPosY;
                    woodwork = true;
                } else {
                    // right side of pitch
                    normal = (nextPosXZ - V3(pitchHalfW, 0, goalHeight)).GetNormalized(V3(0, 0, -1));
                    float nextPosY = nextPos.coords[1];
                    nextPos = V3(pitchHalfW, 0, goalHeight) + normal * (postRadius + ballRadius);
                    nextPos.coords[1] = nextPosY;
                    woodwork = true;
                }

                V3 momentumPredictXZ = momentumPredict * V3(1, 0, 1);
                momentumPredict = (momentumPredictXZ.GetNormalized(normal) + (normal * 1.1f)).GetNormalized() * momentumPredictXZ.GetLength() * postAbsorbInv + (V3(0, 1, 0) * momentumPredict.coords[1]);
            }

            if (woodwork) {
                if (onGoalpostSound)
                    onGoalpostSound(clamp(momentumPredict.GetLength() * 0.05f, 0.01f, 1.0f) * 0.5f);  // audio_volume 0.5 缺省并入
            }
        }

        // netting

        if (predictTime_ms <= 10 && netting_enabled) {

            bool ballIsInGoal = inGoal;
            signed int inGoalSign = ballIsInGoal ? 1 : -1;

            bool behindBackline = std::fabs(nextPos.coords[0]) > pitchHalfW + 0.11f;
            bool behindGoalBack = std::fabs(nextPos.coords[0]) > pitchHalfW + goalDepth + 0.11f;
            bool beforeGoalBack = std::fabs(nextPos.coords[0]) < pitchHalfW + goalDepth - 0.11f;
            bool belowGoalHeight = nextPos.coords[2] < goalHeight + 0.11f;
            bool betweenGoalWidth = std::fabs(nextPos.coords[1]) < goalHalfWidth - 0.11f;

            // side netting

            if ((ballIsInGoal && !betweenGoalWidth && behindBackline)) {
                float netDist;
                netDist = std::fabs(std::fabs(nextPos.coords[1]) - goalHalfWidth);
                netDist = clamp(netDist, 0, 1);
                float power = std::pow(netDist, powFactor) *
                              -signSide(nextPos.coords[1]) * inGoalSign;

                // net is stuck to woodwork so lay off there
                float woodworkTensionBiasInv = clamp((std::fabs(momentumPredict.coords[0]) - pitchHalfW) * 2.0f, 0.0f, 1.0f);
                float adaptedPowerFac = powerFac + (1.0f - woodworkTensionBiasInv) * 3.0f;

                momentumPredict.coords[1] = momentumPredict.coords[1] * netAbsorbInv + power * adaptedPowerFac * (100 * timeStep);

                if (predictTime_ms == 10) ballTouchesNet = true;
            }

            // rear netting

            if ((ballIsInGoal && !beforeGoalBack && behindBackline)) {
                float netDist;
                netDist = std::fabs(std::fabs(nextPos.coords[0]) - (pitchHalfW + goalDepth));
                netDist = clamp(netDist, 0, 1);
                float power = std::pow(netDist, powFactor) *
                              -signSide(nextPos.coords[0]) * inGoalSign;
                momentumPredict.coords[0] = momentumPredict.coords[0] * netAbsorbInv + power * powerFac * (100 * timeStep);

                if (predictTime_ms == 10) ballTouchesNet = true;
            }

            // top netting

            if ((ballIsInGoal && !belowGoalHeight && behindBackline)) {
                float netDist;
                netDist = std::fabs(std::fabs(nextPos.coords[2]) - goalHeight);
                netDist = clamp(netDist, 0, 1);
                float power = std::pow(netDist, powFactor) * -inGoalSign;

                // net is stuck to woodwork so lay off there
                float woodworkTensionBiasInv = clamp((std::fabs(momentumPredict.coords[0]) - pitchHalfW) * 2.0f, 0.0f, 1.0f);
                float adaptedPowerFac = powerFac + (1.0f - woodworkTensionBiasInv) * 3.0f;

                momentumPredict.coords[2] = momentumPredict.coords[2] * netAbsorbInv + power * adaptedPowerFac * (100 * timeStep);

                if (predictTime_ms == 10) ballTouchesNet = true;
            }

        } // </goal collisions>

        // calculate rotation

        if (nextPos.coords[2] < 0.11f + c.grassHeight && groundRotationEffects_enabled) {

            // ground friction induced rotation
            radian xR, yR;

            // x movement causes roll over y axis.. so this is correct ;)
            float radius = 0.11f;
            xR = momentumPredict.coords[1] / radius;
            yR = momentumPredict.coords[0] / radius;

            // clamp, because we can not rotate faster than this or the maths don't know what direction to rotate into anymore
            Quat rotX;
            rotX.SetAngleAxis(clamp(xR * 0.001f, -pi * 0.49f, pi * 0.49f), V3(-1, 0, 0));
            Quat rotY;
            rotY.SetAngleAxis(clamp(yR * 0.001f, -pi * 0.49f, pi * 0.49f), V3(0, 1, 0));

            Quat groundRot = rotX * rotY;

            Quat oldToNewRotation = rotationPredict_ms.GetRotationTo(groundRot).GetNormalized();
            radian rotationChangePerSecond = std::fabs(oldToNewRotation.GetRotationAngle(Quat(0, 0, 0, 1))) * 1000.0f;

            radian maxRotationChangePerSecond = 1.0f * pi * grassInfluenceBias;
            if (frictionFactor > 0.0f) {
                maxRotationChangePerSecond += 4.0f * pi;
            }
            volatile radian factor = 1.0f;
            if (rotationChangePerSecond > maxRotationChangePerSecond) {
                factor = maxRotationChangePerSecond / rotationChangePerSecond;
            }
            if (factor < 1.0f) {
                oldToNewRotation = oldToNewRotation.GetRotationMultipliedBy(factor);
            }

            Quat newRotationPredict_ms = oldToNewRotation * rotationPredict_ms;

            // rotation induced ground friction

            radian x, y, z;
            rotationPredict_ms.GetAngles(x, y, z);
            x = -x;

            // how fast the ball would move if we took 100% of its rotational velo
            V3 ballRotationMomentum;
            ballRotationMomentum.coords[0] = y * radius * 1000.0f;
            ballRotationMomentum.coords[1] = x * radius * 1000.0f;

            // mix (not sure if mathematically correct, i think so, but maybe check out on a rainy sunday once)
            float rotBias = 0.01f; // lower == ball is lighter. higher == pitch/ball contact seems more 'rubbery'
            rotBias *= grassInfluenceBias;

            if (frictionFactor > 0.0f) {
                rotBias += 0.5f * frictionFactor;
            }
            rotBias = clamp(rotBias, 0.0f, 1.0f);
            momentumPredict.coords[0] = momentumPredict.coords[0] * (1.0f - rotBias) + ballRotationMomentum.coords[0] * rotBias;
            momentumPredict.coords[1] = momentumPredict.coords[1] * (1.0f - rotBias) + ballRotationMomentum.coords[1] * rotBias;

            // finally, add the previously calculated ground friction induced rotation
            rotationPredict_ms = newRotationPredict_ms;
        }

        // magnus effect (swerve)

        if (swerve_enabled) {
            V3 rotVec;
            rotationPredict_ms.GetAngles(rotVec.coords[0], rotVec.coords[1], rotVec.coords[2]);
            rotVec *= 10.0f;

            // magnus effect has a strength curve that goes down after a certain velocity
            float swerveAmount = NormalizedClamp(momentumPredict.GetLength(), 0.0f, 70.0f);
            // http://www.wolframalpha.com/input/?i=sin%28x+*+pi+*+0.7%29+^+2.2+from+x+%3D+0+to+1
            swerveAmount = std::pow(std::sin(swerveAmount * pi * 0.94f), 2.6f);
            V3 adaptedMomentumPredict = momentumPredict.GetNormalized(0) * swerveAmount * 30.0f;

            V3 swerve = adaptedMomentumPredict.GetCrossProduct(-rotVec) * 1.0;

            momentumPredict += swerve * timeStep;
        }

        // predict next ms

        nextPos += momentumPredict * timeStep;

        V3 rotationVector;
        rotationPredict_ms.GetAngles(rotationVector.coords[0], rotationVector.coords[1], rotationVector.coords[2]);
        rotationVector *= timeStep / 0.001f;
        Quat rotationPredictTimeStepped;
        rotationPredictTimeStepped.SetAngles(rotationVector.coords[0], rotationVector.coords[1], rotationVector.coords[2]);

        nextOrientation = rotationPredictTimeStepped * nextOrientation;

        if (predictTime_ms % 10 == 0) {

            if (autoDegrade_timeStep) {
                if (predictTime_ms == 100) timeStep = 0.005f;
                if (predictTime_ms == 200) timeStep = 0.01f;
            }

            predictions[predictTime_ms / 10] = nextPos;
        }

        if (predictTime_ms == 10) {
            newMomentum = momentumPredict;
            newRotation_ms = rotationPredict_ms;
            orientPrediction = nextOrientation;
        }

        firstTime = false;
    }

    return BallSpatialInfo(newMomentum, newRotation_ms);
}

// FOOT G2b：固定步推进 = CalculatePrediction 的第一步（上游 match 每帧调
// CalculatePrediction 后 newMomentum 即 10ms 后动量——同款语义）。
void Ball::StepPhysics() {
    BallSpatialInfo r = CalculatePrediction(inGoalCallback ? inGoalCallback() : false);
    positionBuffer = positionBuffer + momentum * 0.01f;  // 保守：位置走原动量一步
    momentum = r.momentum;                                // 10ms 后动量（含全部碰撞响应）
    positionBuffer.coords[2] = std::max(positionBuffer.coords[2], 0.11f);
}

} // namespace gpf
