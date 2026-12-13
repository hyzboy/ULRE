#pragma once

/**
 * AssetDomainFacade —— 资产注册域**活信标**门面（fix-asset-object-shells）。
 *
 * 问题：`AssetObject` 外壳（Environment / MaterialData / Geometry）跨帧存活，
 * 而它们指向的注册表由系统持有、可能先析构。只存裸指针时，外壳晚于注册表
 * 调用成员函数就是在一个已销毁对象上取地址 —— 未定义行为，任何「句柄已失效」
 * 的检查都发生在解引用之后，救不了。
 *
 * 做法：注册表在构造时按自己的 `DomainID` 登记 `this`，析构第一件事注销。
 * 外壳只持 `DomainID` + 句柄；解析前先 `Resolve(domain)` 取回仍存活的注册表
 * 指针并与缓存指针比对，不等（或为空）即 fail-closed —— 全程不解引用旧指针。
 *
 * 线程约定：主线程（与各资产注册表一致）。
 */

#include <hgl/CoreType.h>
#include <hgl/type/ValueArray.h>

namespace hgl
{
    class AssetDomainFacade
    {
    public:

        static AssetDomainFacade &Get()
        {
            static AssetDomainFacade instance;
            return instance;
        }

        /// 登记一个存活注册域；domain 为 0 / owner 为空 ⇒ 拒绝。
        bool Register(const uint64 domain, const void *owner)
        {
            if (domain == 0 || !owner)
                return false;

            if (Resolve(domain))
                return false;               // 同域重复登记：调用方逻辑错误，不覆盖

            return entries.Add(Entry{domain, owner}) >= 0;
        }

        /// 注销（domain + owner 双匹配，避免旧注册表误删新注册表）。
        void Unregister(const uint64 domain, const void *owner)
        {
            for (int i = entries.GetCount() - 1; i >= 0; --i)
                if (entries[i].domain == domain && entries[i].owner == owner)
                    entries.Delete(i, 1);
        }

        /// 该域当前存活的注册表指针；未登记 / 已析构 ⇒ nullptr。
        const void *Resolve(const uint64 domain) const
        {
            if (domain == 0)
                return nullptr;

            for (int i = 0; i < entries.GetCount(); ++i)
                if (entries[i].domain == domain)
                    return entries[i].owner;

            return nullptr;
        }

        /// 登记项数（诊断 / 测试用：关闭后必须归零）。
        int GetCount() const { return entries.GetCount(); }

    private:

        struct Entry
        {
            uint64       domain = 0;
            const void * owner  = nullptr;
        };

        ValueArray<Entry> entries;
    };
}//namespace hgl
