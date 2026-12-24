#include<hgl/scene/particle/SpaceTransformContract.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>

using namespace hgl;
using namespace hgl::scene::particle;

static int g_fail = 0;

#define CHECK(cond)                                                               \
    do {                                                                          \
        if (!(cond)) {                                                            \
            GLogError(u8"判据失败：%s（%s:%d）", #cond, __FILE__, __LINE__);      \
            ++g_fail;                                                             \
        }                                                                         \
    } while (0)

static bool Near(float a, float b, float eps = 1e-4f)
{
    return std::abs(a - b) <= eps;
}

static bool NearV3(const glm::vec3 &a, const glm::vec3 &b, float eps = 1e-4f)
{
    return Near(a.x, b.x, eps) && Near(a.y, b.y, eps) && Near(a.z, b.z, eps);
}

static void TestPositionAndDirectionDistinction()
{
    // +90 deg around X: local +Y -> world +Z, local +Z -> world -Y.
    const glm::mat4 parent = glm::rotate(glm::mat4(1.0f), glm::radians(90.0f), glm::vec3(1, 0, 0));
    const glm::mat4 model = glm::translate(glm::mat4(1.0f), glm::vec3(1, 2, 3));
    const glm::mat4 world = ComposeWorldTransform(parent, model);

    CHECK(NearV3(glm::vec3(TransformPosition(world, glm::vec4(0, 0, 0, 1))), glm::vec3(1, -3, 2)));
    CHECK(NearV3(TransformDirection(parent, glm::vec3(0, 1, 0)), glm::vec3(0, 0, 1)));
    CHECK(NearV3(TransformVelocity(parent, glm::vec3(0, 0, 1)), glm::vec3(0, -1, 0)));
    // Direction must not receive translation.
    CHECK(NearV3(TransformDirection(model, glm::vec3(0, 0, 1)), glm::vec3(0, 0, 1)));
}

static void TestNormalUsesInverseTranspose()
{
    const glm::mat4 scale = glm::scale(glm::mat4(1.0f), glm::vec3(2.0f, 4.0f, 1.0f));
    const glm::vec3 n(1.0f, 1.0f, 0.0f); // tangent to a 2x4 scaled unit sphere
    const glm::vec3 normal = TransformNormal(scale, n);
    // Inverse transpose gives (0.5, 0.25, 0); transforming as direction would give (2,4,0).
    CHECK(NearV3(normal, glm::vec3(0.5f, 0.25f, 0.0f)));
    CHECK(!NearV3(TransformDirection(scale, n), normal));

    const glm::mat4 singular = glm::scale(glm::mat4(1.0f), glm::vec3(1.0f, 0.0f, 1.0f));
    CHECK(NearV3(TransformNormal(singular, n), glm::vec3(0.0f)));
}

static void TestMirrorAndRotation()
{
    const glm::mat4 mirror = glm::scale(glm::mat4(1.0f), glm::vec3(-1.0f, 1.0f, 1.0f));
    CHECK(glm::determinant(glm::mat3(mirror)) < 0.0f);
    CHECK(!HasShear(mirror));

    const glm::quat q = glm::angleAxis(glm::radians(90.0f), glm::vec3(0, 0, 1));
    const glm::quat changed = TransformRotation(mirror, q);
    const glm::vec3 rotated = changed * glm::vec3(1, 0, 0);
    // Mirror conjugation flips the rotation axis, so local +X rotates to -Y.
    CHECK(NearV3(rotated, glm::vec3(0, -1, 0)));

    const glm::quat degenerate = TransformRotation(glm::scale(glm::mat4(1.0f), glm::vec3(0.0f)), q);
    CHECK(IsFinite(degenerate));
}

static void TestShearDetection()
{
    const glm::mat4 rotate = glm::rotate(glm::mat4(1.0f), 0.7f, glm::vec3(0, 0, 1));
    const glm::mat4 non_uniform = glm::scale(glm::mat4(1.0f), glm::vec3(2.0f, 3.0f, 4.0f));
    CHECK(!HasShear(rotate * non_uniform)); // column scale stays orthogonal

    glm::mat4 shear(1.0f);
    shear[0][1] = 0.5f; // X column gains Y component
    CHECK(HasShear(shear));
    CHECK(HasShear(glm::scale(glm::mat4(1.0f), glm::vec3(0.0f))));
}

static void TestParentCompositionAndReparent()
{
    const glm::mat4 old_parent = glm::translate(glm::mat4(1.0f), glm::vec3(10, 0, 0));
    const glm::mat4 old_local = glm::translate(glm::mat4(1.0f), glm::vec3(1, 0, 0));
    const glm::mat4 new_parent = glm::translate(glm::mat4(1.0f), glm::vec3(0, 5, 0))
                               * glm::rotate(glm::mat4(1.0f), glm::radians(90.0f), glm::vec3(0, 0, 1));

    glm::mat4 new_local;
    CHECK(ReparentPreserveWorld(old_parent, new_parent, old_local, new_local));
    const glm::mat4 expected = old_parent * old_local;
    const glm::mat4 actual = new_parent * new_local;
    CHECK(NearV3(glm::vec3(expected[3]), glm::vec3(actual[3])));

    const glm::mat4 degenerate = glm::scale(glm::mat4(1.0f), glm::vec3(0.0f));
    CHECK(!ReparentPreserveWorld(old_parent, degenerate, old_local, new_local));
}

static void TestEmitterVelocityInheritance()
{
    EmitterMotion motion;
    motion.linear_velocity = glm::vec3(1, 0, 0);
    motion.angular_velocity = glm::vec3(0, 0, 2);
    // Offset +X, omega +Z -> velocity contribution +Y of length 2.
    CHECK(NearV3(ComputeEmitterPointVelocity(motion, glm::vec3(1, 0, 0)), glm::vec3(1, 2, 0)));

    const glm::vec3 inherited = ComputeInheritedSpawnVelocity(
        motion, glm::vec3(1, 0, 0), glm::vec3(0, 1, 0), 0.5f);
    // Half emitter velocity + all local spawn velocity expressed in world.
    CHECK(NearV3(inherited, glm::vec3(0.5f, 2.0f, 0.0f)));
    CHECK(NearV3(ComputeEmitterPointVelocity(motion, glm::vec3(0, 0, 1)), glm::vec3(1, 0, 0)));
}

int main()
{
    logger::InitLogger(OS_TEXT("TestSpaceTransformContract"));
    TestPositionAndDirectionDistinction();
    TestNormalUsesInverseTranspose();
    TestMirrorAndRotation();
    TestShearDetection();
    TestParentCompositionAndReparent();
    TestEmitterVelocityInheritance();

    if (g_fail > 0)
    {
        GLogError(u8"=== TestSpaceTransformContract: %d 项判据失败 ===", g_fail);
        return 1;
    }
    GLogInfo(u8"=== TestSpaceTransformContract: 全部测试通过 ===");
    return 0;
}
