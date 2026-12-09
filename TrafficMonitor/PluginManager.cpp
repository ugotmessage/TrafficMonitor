#include "stdafx.h"
#include <Windows.h>
#include <cstddef>
#include <functional>
#include <unordered_map>
#include <locale>
#include <initializer_list>
#include <string.h>
#include "DrawTextManager.h"
#include "PluginManager.h"
#include "Common.h"
#include "TrafficMonitor.h"
#include "IniHelper.h"
#include <dxgi.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <array>
#include <mutex>

namespace
{
    // Native display items reuse the existing extensible item UI and stable IDs.
    // They are linked into TrafficMonitor.exe; no plugin DLL is loaded.
    struct DiskSpace
    {
        unsigned long long total{};
        unsigned long long free{};
        bool valid{};
    };

    std::array<DiskSpace, 26> g_disk_space{};
    std::mutex g_disk_space_mutex;
    int g_disk_warning_percent = 10;
    bool g_include_network_drives = false;

    DiskSpace ReadDiskSpace(int index)
    {
        std::lock_guard<std::mutex> lock(g_disk_space_mutex);
        return g_disk_space[index];
    }

    double UsedPercent(const DiskSpace& disk)
    {
        return disk.valid && disk.total != 0
            ? 100.0 * static_cast<double>(disk.total - disk.free) / static_cast<double>(disk.total) : -1.0;
    }

    std::wstring CapacityText(unsigned long long bytes)
    {
        return CCommon::DataSizeToString(bytes, true).GetString();
    }

    const wchar_t* CapacityNames[] = { IDS_DISK_FREE_SPACE, IDS_DISK_USED_SPACE, IDS_DISK_CAPACITY_USAGE };
    const wchar_t* CapacityLabels[] = { IDS_DISK_FREE_SHORT, IDS_DISK_USED_SHORT, IDS_DISK_CAPACITY_SHORT };
    const wchar_t* CapacityIds[] = { L"free", L"used", L"percent" };

    class DiskCapacityItem final : public IPluginItem
    {
    public:
        DiskCapacityItem(wchar_t drive, int mode) : m_drive(drive), m_mode(mode)
        {
            m_id = L"builtin_disk_capacity_" + std::wstring(1, drive) + L"_" + CapacityIds[mode];
            const std::wstring prefix = std::wstring(1, drive) + L": ";
            m_name = prefix + CCommon::LoadText(CapacityNames[mode]).GetString();
            m_label = prefix + CCommon::LoadText(CapacityLabels[mode]).GetString() + L" ";
        }
        const wchar_t* GetItemName() const override { return m_name.c_str(); }
        const wchar_t* GetItemId() const override { return m_id.c_str(); }
        const wchar_t* GetItemLableText() const override { return m_label.c_str(); }
        const wchar_t* GetItemValueText() const override
        {
            // The sampler runs on the monitor thread; formatting is local to
            // the calling thread and does not expose a mutable shared string.
            thread_local std::wstring value;
            const DiskSpace disk = ReadDiskSpace(m_drive - L'A');
            if (!disk.valid)
                value = L"--";
            else if (m_mode == 0)
                value = CapacityText(disk.free);
            else if (m_mode == 1)
                value = CapacityText(disk.total - disk.free);
            else
                value = std::to_wstring(static_cast<int>(UsedPercent(disk) + 0.5)) + L"%";
            return value.c_str();
        }
        const wchar_t* GetItemValueSampleText() const override
        {
            return m_mode == 2 ? L"100%" : L"8888.88 GB";
        }
        int Usage() const
        {
            const DiskSpace disk = ReadDiskSpace(m_drive - L'A');
            return m_mode == 2 && disk.valid ? static_cast<int>(UsedPercent(disk) + 0.5) : -1;
        }
        bool Low() const
        {
            const DiskSpace disk = ReadDiskSpace(m_drive - L'A');
            return g_disk_warning_percent > 0 && disk.valid
                && (100.0 - UsedPercent(disk)) < g_disk_warning_percent;
        }

    private:
        wchar_t m_drive;
        int m_mode;
        std::wstring m_id, m_name, m_label;
    };

    struct VramSnapshot
    {
        std::wstring adapter;
        unsigned long long total{};
        unsigned long long used{};
        bool valid{};
    };

    std::mutex g_vram_mutex;
    VramSnapshot g_vram;

    VramSnapshot ReadVram()
    {
        std::lock_guard<std::mutex> lock(g_vram_mutex);
        return g_vram;
    }

    // Use DXGI only for the hardware capacity and adapter identity.
    // QueryVideoMemoryInfo reports process usage, not the system-wide usage.
    bool FindVramAdapter(DXGI_ADAPTER_DESC1& best)
    {
        HMODULE module = ::LoadLibraryW(L"dxgi.dll");
        if (!module)
            return false;
        using CreateFactory = HRESULT(WINAPI*)(REFIID, void**);
        const auto create = reinterpret_cast<CreateFactory>(::GetProcAddress(module, "CreateDXGIFactory1"));
        IDXGIFactory1* factory = nullptr;
        if (create && SUCCEEDED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))))
        {
            for (UINT index = 0; ; ++index)
            {
                IDXGIAdapter1* adapter = nullptr;
                if (FAILED(factory->EnumAdapters1(index, &adapter)))
                    break;
                DXGI_ADAPTER_DESC1 desc{};
                if (SUCCEEDED(adapter->GetDesc1(&desc))
                    && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
                    && desc.DedicatedVideoMemory > best.DedicatedVideoMemory)
                    best = desc;
                adapter->Release();
            }
            factory->Release();
        }
        ::FreeLibrary(module);
        return best.DedicatedVideoMemory > 0;
    }

    class VramCounter
    {
    public:
        ~VramCounter() { if (m_query) ::PdhCloseQuery(m_query); }
        bool Read(const LUID& luid, unsigned long long& used)
        {
            if (!m_query)
            {
                if (::PdhOpenQueryW(nullptr, 0, &m_query) != ERROR_SUCCESS)
                    return false;
                if (::PdhAddEnglishCounterW(m_query, L"\\GPU Adapter Memory(*)\\Dedicated Usage", 0, &m_counter) != ERROR_SUCCESS)
                {
                    ::PdhCloseQuery(m_query);
                    m_query = nullptr;
                    return false;
                }
            }
            if (::PdhCollectQueryData(m_query) != ERROR_SUCCESS)
                return false;
            DWORD bytes = 0, count = 0;
            constexpr DWORD format = PDH_FMT_LARGE | PDH_FMT_NOCAP100 | PDH_FMT_NOSCALE;
            if (::PdhGetFormattedCounterArrayW(m_counter, format, &bytes, &count, nullptr) != PDH_MORE_DATA || bytes == 0)
                return false;
            // Allocate aligned storage for the PDH item array and trailing strings.
            std::vector<unsigned long long> buffer((bytes + sizeof(unsigned long long) - 1) / sizeof(unsigned long long));
            auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer.data());
            if (::PdhGetFormattedCounterArrayW(m_counter, format, &bytes, &count, items) != ERROR_SUCCESS)
                return false;
            CString instance;
            instance.Format(L"luid_0x%08lx_0x%08lx_phys_0",
                static_cast<unsigned long>(luid.HighPart), static_cast<unsigned long>(luid.LowPart));
            for (DWORD i = 0; i < count; ++i)
            {
                const auto& value = items[i].FmtValue;
                if (items[i].szName && _wcsicmp(items[i].szName, instance.GetString()) == 0
                    && (value.CStatus == PDH_CSTATUS_VALID_DATA || value.CStatus == PDH_CSTATUS_NEW_DATA)
                    && value.largeValue >= 0)
                {
                    used = static_cast<unsigned long long>(value.largeValue);
                    return true;
                }
            }
            return false;
        }
    private:
        PDH_HQUERY m_query{};
        PDH_HCOUNTER m_counter{};
    };

    int VramPercent(const VramSnapshot& vram)
    {
        if (!vram.valid || !vram.total)
            return -1;
        // Keep percentage within the physical capacity while retaining the
        // actual byte count (WDDM allocations can exceed physical capacity).
        const double percent = 100.0 * static_cast<double>(vram.used) / static_cast<double>(vram.total);
        return static_cast<int>((std::min)(100.0, percent) + 0.5);
    }

    std::wstring VramGB(unsigned long long bytes)
    {
        CString text;
        text.Format(L"%.2f GB", static_cast<double>(bytes) / 1073741824.0);
        return text.GetString();
    }

    class VramItem final : public IPluginItem
    {
    public:
        explicit VramItem(int mode) : m_mode(mode)
        {
            const wchar_t* names[] = { IDS_VRAM_USAGE, IDS_VRAM_USED, IDS_VRAM_FREE };
            const wchar_t* labels[] = { L"VRAM: ", IDS_VRAM_USED_SHORT, IDS_VRAM_FREE_SHORT };
            const wchar_t* ids[] = { L"builtin_vram_percent", L"builtin_vram_used", L"builtin_vram_free" };
            m_name = CCommon::LoadText(names[mode]).GetString();
            m_label = mode == 0 ? labels[0] : std::wstring(CCommon::LoadText(labels[mode]).GetString()) + L": ";
            m_id = ids[mode];
        }
        const wchar_t* GetItemName() const override { return m_name.c_str(); }
        const wchar_t* GetItemId() const override { return m_id.c_str(); }
        const wchar_t* GetItemLableText() const override { return m_label.c_str(); }
        const wchar_t* GetItemValueText() const override
        {
            thread_local std::wstring text;
            const auto vram = ReadVram();
            if (!vram.valid)
                text = L"--";
            else if (m_mode == 0)
                text = std::to_wstring(VramPercent(vram)) + L"%";
            else if (m_mode == 1)
                text = VramGB(vram.used) + L" / " + VramGB(vram.total);
            else
                text = VramGB(vram.used < vram.total ? vram.total - vram.used : 0);
            return text.c_str();
        }
        const wchar_t* GetItemValueSampleText() const override
        {
            return m_mode == 0 ? L"100%" : m_mode == 1 ? L"888.88 GB / 888.88 GB" : L"888.88 GB";
        }
        int Usage() const { return m_mode == 0 ? VramPercent(ReadVram()) : -1; }
    private:
        int m_mode;
        std::wstring m_name, m_label, m_id;
    };

    std::vector<VramItem> g_vram_items;

    // Reserve once, then keep addresses valid for the lifetime of the app.
    std::vector<DiskCapacityItem> g_capacity_items;

    bool IsSupportedDrive(wchar_t letter)
    {
        const wchar_t root[] = {letter, L':', L'\\', L'\0'};
        const UINT type = ::GetDriveTypeW(root);
        return type == DRIVE_FIXED || (g_include_network_drives && type == DRIVE_REMOTE);
    }
}

#define PLUGIN_UNSUPPORT_VERSION 0      //不被支持的插件版本

CPluginManager::CPluginManager()
{
}

CPluginManager::~CPluginManager()
{
    //卸载插件
    for (const auto& m : m_modules)
        FreeLibrary(m.plugin_module);
}

static wstring WcharArrayToWString(const wchar_t* str)
{
    if (str == nullptr)
        return wstring();
    else
        return wstring(str);
}

void CPluginManager::LoadPlugins()
{
    //从plugins目录下加载插件
    wstring plugin_dir;
    plugin_dir = CCommon::GetModuleDir() + L"plugins";
    vector<wstring> plugin_files;
    CCommon::GetFiles((plugin_dir + L"\\*.dll").c_str(), plugin_files);		//获取Plugins目录下所有的dll文件的文件名
    for (const auto& file : plugin_files)
    {
        //插件信息
        m_modules.push_back(PluginInfo());
        PluginInfo& plugin_info{ m_modules.back() };
        //插件dll的路径
        plugin_info.file_path = plugin_dir + file;
        //插件文件名
        std::wstring file_name{ file };
        if (!file_name.empty() && (file_name[0] == L'\\' || file_name[0] == L'/'))
            file_name = file_name.substr(1);
        //如果插件被禁用，则不加载插件
        if (theApp.m_cfg_data.plugin_disabled.Contains(file_name))
        {
            plugin_info.state = PluginState::PS_DISABLE;
            continue;
        }
        //载入dll
        plugin_info.plugin_module = LoadLibrary(plugin_info.file_path.c_str());
        if (plugin_info.plugin_module == NULL)
        {
            plugin_info.state = PluginState::PS_MUDULE_LOAD_FAILED;
            plugin_info.error_code = GetLastError();
            continue;
        }
        // hook插件导入的User32.dll下的DrawText系列函数
        ReplacePluginDrawTextFunction(plugin_info.plugin_module);
        //获取函数的入口地址
        pfTMPluginGetInstance TMPluginGetInstance = (pfTMPluginGetInstance)::GetProcAddress(plugin_info.plugin_module, "TMPluginGetInstance");
        if (TMPluginGetInstance == NULL)
        {
            plugin_info.state = PluginState::PS_FUNCTION_GET_FAILED;
            plugin_info.error_code = GetLastError();
            continue;
        }
        //创建插件对象
        plugin_info.plugin = TMPluginGetInstance();
        if (plugin_info.plugin == nullptr)
            continue;
        //检查插件版本
        int version = plugin_info.plugin->GetAPIVersion();
        if (version <= PLUGIN_UNSUPPORT_VERSION)
        {
            plugin_info.state = PluginState::PS_VERSION_NOT_SUPPORT;
            continue;
        }

        //调用初始化函数
        if (version >= 7)
        {
            plugin_info.plugin->OnInitialize(&theApp);
        }

        //向插件传递配置文件的路径
        std::wstring config_dir = theApp.m_config_dir;
        config_dir += L"plugins\\";
        if (version >= 2)
        {
            CreateDirectory(config_dir.c_str(), NULL);       //如果plugins不存在，则创建它
            plugin_info.plugin->OnExtenedInfo(ITMPlugin::EI_CONFIG_DIR, config_dir.c_str());
        }

        //获取插件信息
        for (int i{}; i < ITMPlugin::TMI_MAX; i++)
        {
            ITMPlugin::PluginInfoIndex index{ static_cast<ITMPlugin::PluginInfoIndex>(i) };
            plugin_info.properties[index] = WcharArrayToWString(plugin_info.plugin->GetInfo(index));
        }

        //获取插件显示项目
        int index = 0;
        while (true)
        {
            IPluginItem* item = plugin_info.plugin->GetItem(index);
            if (item == nullptr)
                break;
            plugin_info.plugin_items.push_back(item);
            m_plugins.push_back(item);
            m_plguin_item_map[item] = plugin_info.plugin;
            index++;
        }
    }
    LoadDiskCapacityItems();
    LoadVramItems();
    // hook MFC导入的User32.dll下的DrawText系列函数
    ReplaceMfcDrawTextFunction();

    //初始化所有任务栏显示项目
    for (const auto& display_item : AllDisplayItems)
    {
        m_all_display_items_with_plugins.insert(display_item);
    }
    for (const auto& display_item : m_plugins)
    {
        m_all_display_items_with_plugins.insert(display_item);
    }
}

void CPluginManager::LoadDiskCapacityItems()
{
    CIniHelper ini(theApp.m_config_path);
    g_disk_warning_percent = ini.GetInt(L"disk_capacity", L"warning_free_percent", 10);
    if (g_disk_warning_percent < 0 || g_disk_warning_percent > 100)
        g_disk_warning_percent = 10;
    g_include_network_drives = ini.GetBool(L"disk_capacity", L"include_network_drives", false);

    // Preserve the registered letter order across restarts so existing item
    // order and color indices do not shift when a new volume is discovered.
    const auto saved = ini.GetString(L"disk_capacity", L"drive_order", L"");
    for (wchar_t letter : saved)
        if (letter >= L'A' && letter <= L'Z' && m_disk_capacity_drive_order.find(letter) == std::wstring::npos)
            m_disk_capacity_drive_order += letter;
    const DWORD drives = ::GetLogicalDrives();
    for (wchar_t letter = L'A'; letter <= L'Z'; ++letter)
        if ((drives & (1u << (letter - L'A'))) && IsSupportedDrive(letter)
            && m_disk_capacity_drive_order.find(letter) == std::wstring::npos)
            m_disk_capacity_drive_order += letter;

    g_capacity_items.reserve(26 * 3);
    for (wchar_t letter : m_disk_capacity_drive_order)
        for (int mode = 0; mode < 3; ++mode)
            g_capacity_items.emplace_back(letter, mode);
    // Append after existing external items to retain their old indices.
    for (auto& item : g_capacity_items)
        m_plugins.push_back(&item);
}

void CPluginManager::RefreshDiskCapacity()
{
    const DWORD now = ::GetTickCount();
    if (m_disk_capacity_sampled && now - m_disk_capacity_last_sample < 5000)
        return;
    m_disk_capacity_sampled = true;
    m_disk_capacity_last_sample = now;

    std::array<DiskSpace, 26> next{};
    const DWORD drives = ::GetLogicalDrives();
    for (wchar_t letter : m_disk_capacity_drive_order)
    {
        if (!(drives & (1u << (letter - L'A'))) || !IsSupportedDrive(letter))
            continue;
        const wchar_t root[] = {letter, L':', L'\\', L'\0'};
        ULARGE_INTEGER available{}, total{};
        if (::GetDiskFreeSpaceExW(root, &available, &total, nullptr) && total.QuadPart > 0)
        {
            auto& disk = next[letter - L'A'];
            disk.total = total.QuadPart;
            disk.free = available.QuadPart > disk.total ? disk.total : available.QuadPart;
            disk.valid = true;
        }
    }
    // Never hold the lock during Windows disk I/O.
    std::lock_guard<std::mutex> lock(g_disk_space_mutex);
    g_disk_space = next;
}

std::wstring CPluginManager::DiskCapacityTooltip() const
{
    std::wstring result;
    for (wchar_t letter : m_disk_capacity_drive_order)
    {
        const auto disk = ReadDiskSpace(letter - L'A');
        if (!disk.valid)
            continue;
        result += L"\r\n" + std::wstring(1, letter) + L": ";
        result += CCommon::LoadText(IDS_DISK_FREE_SHORT).GetString();
        result += L" " + CapacityText(disk.free) + L" / " + CapacityText(disk.total);
        result += L" (" + std::wstring(CCommon::LoadText(IDS_DISK_USED_SHORT).GetString()) + L" "
            + CapacityText(disk.total - disk.free) + L", "
            + std::to_wstring(static_cast<int>(UsedPercent(disk) + 0.5)) + L"%)";
    }
    return result;
}

void CPluginManager::LoadVramItems()
{
    // Always register stable IDs; RDP or a missing driver may temporarily
    // hide the adapter. Unavailable data is rendered as "--".
    g_vram_items.reserve(3);
    for (int mode = 0; mode < 3; ++mode)
        g_vram_items.emplace_back(mode);
    for (auto& item : g_vram_items)
        m_plugins.push_back(&item);
}

void CPluginManager::RefreshVram()
{
    const DWORD now = ::GetTickCount();
    if (m_vram_sampled && now - m_vram_last_sample < 1000)
        return;
    m_vram_sampled = true;
    m_vram_last_sample = now;

    VramSnapshot next;
    DXGI_ADAPTER_DESC1 desc{};
    if (FindVramAdapter(desc))
    {
        next.adapter = desc.Description;
        next.total = desc.DedicatedVideoMemory;
        static VramCounter counter;
        next.valid = counter.Read(desc.AdapterLuid, next.used);
    }
    std::lock_guard<std::mutex> lock(g_vram_mutex);
    g_vram = std::move(next);
}

std::wstring CPluginManager::VramTooltip() const
{
    const auto vram = ReadVram();
    if (!vram.valid)
        return L"";
    return L"\r\nVRAM (" + vram.adapter + L"): " + VramGB(vram.used) + L" / "
        + VramGB(vram.total) + L" (" + std::to_wstring(VramPercent(vram)) + L"%)";
}

bool CPluginManager::IsDiskCapacityItem(IPluginItem* item) const
{
    return dynamic_cast<DiskCapacityItem*>(item) != nullptr;
}

bool CPluginManager::IsBuiltinMonitorItem(IPluginItem* item) const
{
    return IsDiskCapacityItem(item) || dynamic_cast<VramItem*>(item) != nullptr;
}

bool CPluginManager::IsDiskCapacityLow(IPluginItem* item) const
{
    const auto* disk = dynamic_cast<DiskCapacityItem*>(item);
    return disk != nullptr && disk->Low();
}

int CPluginManager::DiskCapacityUsage(IPluginItem* item) const
{
    const auto* disk = dynamic_cast<DiskCapacityItem*>(item);
    if (disk != nullptr)
        return disk->Usage();
    const auto* vram = dynamic_cast<VramItem*>(item);
    return vram != nullptr ? vram->Usage() : -1;
}

const std::vector<IPluginItem*>& CPluginManager::GetPluginItems() const
{
    return m_plugins;
}

const std::vector<CPluginManager::PluginInfo>& CPluginManager::GetPlugins() const
{
    return m_modules;
}

IPluginItem* CPluginManager::GetItemById(const std::wstring& item_id)
{
    for (const auto& item : m_plugins)
    {
        if (item->GetItemId() == item_id)
            return item;
    }
    return nullptr;
}

IPluginItem* CPluginManager::GetItemByIndex(int index)
{
    if (index >= 0 && index < static_cast<int>(m_plugins.size()))
        return m_plugins[index];
    return nullptr;
}

int CPluginManager::GetItemIndex(IPluginItem* item) const
{
    for (auto iter = m_plugins.begin(); iter != m_plugins.end(); ++iter)
    {
        if (*iter == item)
            return iter - m_plugins.begin();
    }
    return -1;
}

ITMPlugin* CPluginManager::GetPluginByItem(IPluginItem* pItem)
{
    if (pItem == nullptr)
        return nullptr;
    const auto found = m_plguin_item_map.find(pItem);
    return found != m_plguin_item_map.end() ? found->second : nullptr;
}

int CPluginManager::GetPluginIndex(ITMPlugin* plugin) const
{
    for (auto iter = m_modules.begin(); iter != m_modules.end(); ++iter)
    {
        if (iter->plugin == plugin)
            return iter - m_modules.begin();
    }
    return -1;
}

void CPluginManager::EnumPlugin(std::function<void(ITMPlugin*)> func) const
{
    for (const auto& item : m_modules)
    {
        if (item.plugin != nullptr)
        {
            func(item.plugin);
        }
    }
}

void CPluginManager::EnumPluginItem(std::function<void(IPluginItem*)> func) const
{
    for (const auto& item : m_plugins)
    {
        if (item != nullptr)
        {
            func(item);
        }
    }
}

const std::set<CommonDisplayItem>& CPluginManager::AllDisplayItemsWithPlugins()
{
    return m_all_display_items_with_plugins;
}


int CPluginManager::GetItemWidth(IPluginItem* pItem, CDC* pDC)
{
    int width = 0;
    ITMPlugin* plugin = GetPluginByItem(pItem);
    if (plugin != nullptr && plugin->GetAPIVersion() >= 3)
    {
        width = pItem->GetItemWidthEx(pDC->GetSafeHdc());       //优先使用GetItemWidthEx接口获取宽度
    }
    if (width == 0)
    {
        width = theApp.DPI(pItem->GetItemWidth());
    }
    return width;
}

std::wstring CPluginManager::PluginInfo::Property(ITMPlugin::PluginInfoIndex index) const
{
    auto iter = properties.find(index);
    if (iter != properties.end())
        return iter->second;
    return wstring();
}

template <class T>
void inline CopyData(void* from, T* to)
{
    ::memcpy(to, from, sizeof(T));
}

auto inline GetCLocale() noexcept
    -> const std::locale&
{
    const static std::locale restlt{"C"};
    return restlt;
};

/**
 * @brief 将输入的dll名称转大写
 *
 * @param dll_name 输入的dll名称
 * @param expected_length 期望的dll名称长度，不匹配则无操作
 * @return std::string 大写的dll名称
 */
std::string UpperDllName(const char* dll_name, std::size_t expected_length)
{
    std::string result{};
    result.resize(expected_length);
    const char* dll_name_last = &dll_name[expected_length];
    std::transform(dll_name, dll_name_last, result.begin(),
                   [](char c) -> char
                   { return std::toupper(c, GetCLocale()); });
    return result;
}

std::string UpperDllName(const char* dll_name)
{
    std::string result{};
    for (std::size_t i = 0; i < 256; ++i)
    {
        auto current_char = dll_name[i];
        if (current_char == '\0')
        {
            result += '\0';
            break;
        }
        result += std::toupper(current_char, GetCLocale());
    }
    return result;
}

class DllName
{
public:
    class FunctionNameImpl
    {
        using Handler = std::function<void(void**, void*)>;
        friend DllName;

    public:
        /**
         * @brief Construct a new Function Name Impl object
         *
         * @param function_name 函数名称
         * @param on_function_find_handler 当查找到函数时执行的方法，
         类型为std::function<void(void** pp_found_function_address, void* p_args)>
         */
        FunctionNameImpl(const std::string& function_name, Handler on_function_find_handler)
            : m_function_name{function_name}, m_on_function_find_handler{on_function_find_handler}, m_p_function{}
        {
        }
        ~FunctionNameImpl() = default;

        void OnFunctionFind(void** pp_found_fuction, void* p_args) const
        {
            m_on_function_find_handler(pp_found_fuction, p_args);
        }

        auto NameString() const noexcept
            -> const std::string&
        {
            return m_function_name;
        }

    private:
        void* m_p_function;
        Handler m_on_function_find_handler;
        std::string m_function_name;
    };
    using FunctionName = FunctionNameImpl;

private:
    std::unordered_map<void*, FunctionName> m_function_name_map{};
    std::string m_dll_name;

public:
    DllName(const char* dll_name, std::size_t expected_length, std::initializer_list<FunctionName> function_names_in_dll)
        : m_dll_name{UpperDllName(dll_name, expected_length)}
    {
        auto h_dll = ::LoadLibraryA(dll_name);
        if (h_dll)
        {
            for (auto function_name : function_names_in_dll)
            {
                auto* function_pointer =
                    reinterpret_cast<void*>(::GetProcAddress(h_dll, function_name.NameString().c_str()));

                auto exist_it = m_function_name_map.find(function_pointer);
                if (exist_it == m_function_name_map.end())
                {
                    m_function_name_map.emplace(std::move(std::make_pair(function_pointer, function_name)));
                }
            }
            ::FreeLibrary(h_dll);
        }
    }
    ~DllName() = default;

    auto NameString() const noexcept
        -> const std::string&
    {
        return m_dll_name;
    }

    auto MatchFunctionPointer(void* found_pointer) const noexcept
        -> const FunctionName*
    {
        auto it = m_function_name_map.find(found_pointer);
        if (it != m_function_name_map.end())
        {
            return &it->second;
        }
        return nullptr;
    }
};

using FunctionName = DllName::FunctionNameImpl;

class DllMap
{
private:
    std::unordered_map<std::string, DllName> m_dll_name_map;

public:
    DllMap(std::initializer_list<DllName> dll_names)
    {
        for (auto&& dll_name : dll_names)
        {
            auto exist_dll_name = m_dll_name_map.find(dll_name.NameString());
            if (exist_dll_name == m_dll_name_map.end())
            {
                m_dll_name_map.emplace(std::make_pair(dll_name.NameString(), dll_name));
            }
        }
    }
    ~DllMap() = default;

    auto MatchDllName(const char* any_case_string) const
        -> const DllName*
    {
        std::string capital_dll_name = UpperDllName(any_case_string);
        auto it = m_dll_name_map.find(capital_dll_name);
        if (it != m_dll_name_map.end())
        {
            return &it->second;
        }
        return nullptr;
    }
};

#define ARR_ARRLENGTH(c_array) c_array, GetArrayLength(c_array)

void CPluginManager::ReplacePluginDrawTextFunction(HMODULE plgin_dll_module) noexcept
{
    auto* p_plugin_dll_module = reinterpret_cast<BYTE*>(plgin_dll_module);

    auto p_dos_header = reinterpret_cast<PIMAGE_DOS_HEADER>(plgin_dll_module);

    auto p_image_nt_headers = reinterpret_cast<PIMAGE_NT_HEADERS>(
        p_plugin_dll_module + p_dos_header->e_lfanew);

    auto p_optional_header = reinterpret_cast<PIMAGE_OPTIONAL_HEADER>(
        &p_image_nt_headers->OptionalHeader);

    auto import_table_offset =
        p_optional_header->DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    auto p_current_import_desc = reinterpret_cast<PIMAGE_IMPORT_DESCRIPTOR>(
        p_plugin_dll_module + import_table_offset);

    //不区分大小写，需要输入的dll中导入表里User32.dll的4个函数
    static const char user32_dll_name[] = "User32.dll";
    static const DllName dll_names{ARR_ARRLENGTH(user32_dll_name),
                                   {{"DrawTextA", User32DrawTextManager::A::GetReplaceOperation()},
                                    {"DrawTextW", User32DrawTextManager::W::GetReplaceOperation()},
                                    {"DrawTextExA", User32DrawTextManager::ExA::GetReplaceOperation()},
                                    {"DrawTextExW", User32DrawTextManager::ExW::GetReplaceOperation()}}};
    static const DllMap dll_map{{dll_names}};

    while (p_current_import_desc->FirstThunk != NULL)
    {
        const auto* p_import_dll_name = reinterpret_cast<char*>(
            p_plugin_dll_module + p_current_import_desc->Name);

        auto* p_matched_dll_name = dll_map.MatchDllName(p_import_dll_name);
        if (p_matched_dll_name != nullptr)
        {
            //搜索IAT表
            auto p_current_chunk = reinterpret_cast<PIMAGE_THUNK_DATA>(
                p_plugin_dll_module + p_current_import_desc->FirstThunk);

            while (p_current_chunk->u1.AddressOfData != NULL)
            {
                static_assert(sizeof(p_current_chunk->u1.Function) == sizeof(void*), "Length not match!");
                auto p_target_pointer = reinterpret_cast<void**>(&p_current_chunk->u1.Function);

                auto p_matched_function =
                    p_matched_dll_name->MatchFunctionPointer(*p_target_pointer);
                if (p_matched_function != nullptr)
                {
                    p_matched_function->OnFunctionFind(p_target_pointer, nullptr);
                }
                ++p_current_chunk;
            }
        }
        ++p_current_import_desc;
    }
}

void CPluginManager::ReplaceMfcDrawTextFunction() noexcept
{
    HMODULE mfc_module = ::LoadLibraryA("mfc140u.dll");
    if (mfc_module != NULL)
    {
        ReplacePluginDrawTextFunction(mfc_module);
        ::FreeLibrary(mfc_module);
    }
}
