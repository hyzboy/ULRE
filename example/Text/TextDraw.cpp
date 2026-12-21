#include<hgl/io/LoadString.h>
#include<hgl/scene/assets/AssetSourceMount.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/components/TextComponent.h>
#include<hgl/scene/font/FontSource.h>
#include<hgl/scene/font/TextCharSSBO.h>
#include<hgl/color/Color4ub.h>
#include<hgl/app/WorkManager.h>
using namespace hgl::app;
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;
using namespace hgl::mtl;

using namespace hgl;
using namespace hgl::ecs;
using namespace hgl::scene;

class TextDrawApp:public WorkObject
{
private:

    ECSContext *        ecs_world           = nullptr;
    FontSourceLease     fs;

protected:

    bool InitTextRenderable()
    {
        U16String str;

        // LoadString* 只认真实路径：包裹 URI 先经挂载索引折叠，折叠失败退回原文
        OSString text_path = OS_TEXT("pack(res):text/道德经.txt");
        OSString folded;
        if(ResolveAssetPhysicalPath(text_path, folded))
            text_path = folded;

        LoadStringFromTextFile(str, text_path);

        if(str.IsEmpty())
            return(false);

        ecs_world = GetECSContext();
        if(!ecs_world)
            return(false);

        // Create font source
        fs = CreateFontSource(OS_TEXT("微软雅黑"), 24);
        if(!fs)
            return(false);

        // Create entity with TextComponent
        auto* entity = ecs_world->CreateEntity();
        if(!entity)
            return(false);

        auto text_comp = entity->AddComponent<TextComponent>();
        if(!text_comp)
            return(false);

        hgl::scene::layout::CharStyle cs{};

        cs.text_color = HGL_U8_TO_RGBA8(255, 255, 255, 255);

        // Just set text and font - TextRenderPipeline handles the rest!
        text_comp->SetText(str);
        text_comp->SetFontSource(fs);
        text_comp->SetStartPosition({0, 0});
        text_comp->SetCharStyle(cs);

        return(true);
    }

public:
    bool Init() override
    {
        if(!InitTextRenderable())
            return(false);

        return(true);
    }
};//class TextDrawApp:public WorkObject

int os_main(int argc, os_char **argv)
{
    return RunFramework<TextDrawApp>(OS_TEXT("TextDraw"), argc, argv, 2560, 1440);
}

