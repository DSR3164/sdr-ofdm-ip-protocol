#include "gui/app.hpp"
#include "gui/gui_layer.hpp"
#include "gui/ip_dev.hpp"
#include "gui/phy_dev.hpp"

#include <GL/glew.h>
#include <backends/imgui_impl_opengl3.h>
#include <backends/imgui_impl_sdl2.h>
#include <fftw3.h>
#include <filesystem>
#include <imgui.h>
#include <new>
#include <stdexcept>
#include <string>
#include <vector>

extern float lat;

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <imgui.h>
#include <span>
#include <stdexcept>
#include <string>

namespace
{
    struct ChannelStyle {
        ImU32 color;
        const char *name;
    };

    ChannelStyle style_of(DLChannel t)
    {
        switch (t)
        {
        case DLChannel::EMPTY_DATA:
            return { IM_COL32(60, 60, 60, 255), "DATA (FREE)" };
        case DLChannel::EMPTY_CTRL:
            return { IM_COL32(90, 90, 90, 255), "CTRL (FREE)" };
        case DLChannel::PILOT:
            return { IM_COL32(230, 200, 70, 255), "DMRS" };
        case DLChannel::GUARD:
            return { IM_COL32(30, 30, 30, 255), "GUARD" };
        case DLChannel::DATA:
            return { IM_COL32(150, 220, 40, 255), "DATA" };
        case DLChannel::CTRL:
            return { IM_COL32(80, 210, 235, 255), "CTRL" };
        case DLChannel::SS:
            return { IM_COL32(170, 120, 240, 255), "SYNC" };
        }
        return { IM_COL32(255, 0, 0, 255), "?" };
    }

    constexpr DLChannel kAllChannels[] = {
        DLChannel::EMPTY_DATA, DLChannel::EMPTY_CTRL, DLChannel::PILOT, DLChannel::GUARD,
        DLChannel::DATA, DLChannel::CTRL, DLChannel::SS
    };
} // namespace

void draw_grid_map(std::span<const DLChannel> map, size_t num_symbols, size_t num_sc, GridMapView &view)
{
    constexpr float label_w = 30.0f;
    constexpr float ruler_h = 16.0f;
    static bool trac = true;
    static bool fit = false;

    if (num_symbols == 0 || num_sc == 0 || map.size() < num_symbols * num_sc)
    {
        ImGui::Text("Карта пуста или размер не совпадает: получено %zu, ожидалось %zu (%zu x %zu)", map.size(), num_symbols * num_sc, num_symbols, num_sc);
        return;
    }

    if (not trac)
    {
        ImGui::SetNextItemWidth(160);
        ImGui::SliderFloat("ширина RE", &view.cell_w, 1.0f, 16.0f, "%.1f px");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(160);
        ImGui::SliderFloat("высота символа", &view.cell_h, 2.0f, 40.0f, "%.0f px");
        ImGui::SameLine();
        fit = ImGui::Button("Подогнать");
        ImGui::SameLine();
    }

    ImGui::Checkbox("Auto Size", &trac);
    if (trac)
        ImGui::SameLine();

    for (size_t i = 0; i < std::size(kAllChannels); ++i)
    {
        const auto st = style_of(kAllChannels[i]);
        if (i > 0)
            ImGui::SameLine();
        ImGui::ColorButton(("##leg" + std::to_string(i)).c_str(), ImGui::ColorConvertU32ToFloat4(st.color), ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoPicker, ImVec2(12, 12));
        ImGui::SameLine();
        ImGui::TextUnformatted(st.name);
    }

    ImGuiWindowFlags child_flags = ImGuiWindowFlags_HorizontalScrollbar;
    if (trac)
        child_flags |= ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;

    ImGui::BeginChild("##gridmap", ImVec2(0, 0), true, child_flags);

    if (fit || trac)
    {
        const ImVec2 avail = ImGui::GetContentRegionAvail();
        const float sb = trac ? 0.0f : ImGui::GetStyle().ScrollbarSize;

        const float w = (avail.x - label_w - sb) / static_cast<float>(num_sc);
        const float h = (avail.y - ruler_h - sb) / static_cast<float>(num_symbols);

        view.cell_w = std::clamp(w, 1.0f, 16.0f);
        view.cell_h = std::clamp(h, 2.0f, 40.0f);
        fit = false;
    }

    if (trac)
    {
        ImGui::SetScrollX(0.0f);
        ImGui::SetScrollY(0.0f);
    }

    const float gap = (view.cell_w >= 3.0f) ? 1.0f : 0.0f;

    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float grid_x = origin.x + label_w;
    const float grid_y = origin.y + ruler_h;

    ImGui::Dummy(ImVec2(label_w + num_sc * view.cell_w, ruler_h + num_symbols * view.cell_h));

    const ImVec2 clip_min = dl->GetClipRectMin();
    const ImVec2 clip_max = dl->GetClipRectMax();
    const size_t sc_first = static_cast<size_t>(std::max(0.0f, std::floor((clip_min.x - grid_x) / view.cell_w)));
    const size_t sc_last = std::min(num_sc, static_cast<size_t>(std::max(0.0f, std::ceil((clip_max.x - grid_x) / view.cell_w))) + 1);

    for (size_t sc = (sc_first / 10) * 10; sc < sc_last; sc += 10)
    {
        const float x = grid_x + sc * view.cell_w;
        dl->AddLine(ImVec2(x, grid_y - 4), ImVec2(x, grid_y), IM_COL32(150, 150, 150, 255));
        if (view.cell_w * 10 >= 28.0f || sc % 50 == 0)
            dl->AddText(ImVec2(x + 2, origin.y), IM_COL32(150, 150, 150, 255), std::to_string(sc).c_str());
    }

    for (size_t sym = 0; sym < num_symbols; ++sym)
    {
        const float y = grid_y + sym * view.cell_h;
        dl->AddText(ImVec2(origin.x, y + (view.cell_h - ImGui::GetTextLineHeight()) * 0.5f), IM_COL32(150, 150, 150, 255), std::to_string(sym).c_str());

        for (size_t sc = sc_first; sc < sc_last; ++sc)
        {
            const float x = grid_x + sc * view.cell_w;
            dl->AddRectFilled(ImVec2(x, y), ImVec2(x + view.cell_w - gap, y + view.cell_h - 1.0f), style_of(map[sym * num_sc + sc]).color);
        }
    }

    if (ImGui::IsWindowHovered())
    {
        const ImVec2 m = ImGui::GetMousePos();
        const float fx = (m.x - grid_x) / view.cell_w;
        const float fy = (m.y - grid_y) / view.cell_h;
        if (fx >= 0 && fy >= 0)
        {
            const size_t sc = static_cast<size_t>(fx);
            const size_t sym = static_cast<size_t>(fy);
            if (sc < num_sc && sym < num_symbols)
            {
                dl->AddRect(ImVec2(grid_x + sc * view.cell_w, grid_y + sym * view.cell_h), ImVec2(grid_x + (sc + 1) * view.cell_w, grid_y + (sym + 1) * view.cell_h), IM_COL32(255, 255, 255, 255));
                ImGui::SetTooltip("sym %zu, sc %zu\nRB %zu, offset %zu\n%s", sym, sc, sc / 12, sc % 12, style_of(map[sym * num_sc + sc]).name);
            }
        }
    }

    ImGui::EndChild();
}

App::App(const std::string &title, int width, int height, DSP &dsp_config)
    : dsp_config_(dsp_config)
{
    SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER);
    window = SDL_CreateWindow(title.c_str(), SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, width, height, SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE);
    gl_context = SDL_GL_CreateContext(window);
    if (gl_context == nullptr)
        throw std::runtime_error(std::string("SDL_GL_CreateContext failed: ") + SDL_GetError());

    glewExperimental = GL_TRUE;
    const GLenum glew_status = glewInit();
    if (glew_status != GLEW_OK)
        throw std::runtime_error(reinterpret_cast<const char *>(glewGetErrorString(glew_status)));
    while (glGetError() != GL_NO_ERROR)
    {
    }

    vsync_state = true;
    SDL_GL_SetSwapInterval(0);

    ImGui::CreateContext();
    ImPlot::CreateContext();
    setup_theme();
    setup_plotTheme();
    std::filesystem::path exe_dir = std::filesystem::canonical(std::filesystem::path(SDL_GetBasePath()));
    static std::string ini_path = (exe_dir.parent_path() / "config" / "imgui.ini").string();
    ImGuiIO &io = ImGui::GetIO();
    io.Fonts->AddFontFromFileTTF((exe_dir.parent_path() / "resources" / "fonts" / "CascadiaMono-VariableFont_wght.ttf").string().c_str(), 16.0f);
    io.IniFilename = ini_path.c_str();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;

    ImGui_ImplSDL2_InitForOpenGL(window, gl_context);
    ImGui_ImplOpenGL3_Init("#version 330");
}

App::~App()
{
    for (WaterfallData *waterfall : gpu_waterfalls)
    {
        if (waterfall != nullptr && waterfall->texture != 0)
        {
            const GLuint texture = static_cast<GLuint>(waterfall->texture);
            glDeleteTextures(1, &texture);
            waterfall->texture = 0;
        }
    }
    gpu_waterfalls.clear();

    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplSDL2_Shutdown();
    ImPlot::DestroyContext();
    ImGui::DestroyContext();
    SDL_GL_DeleteContext(gl_context);
    SDL_DestroyWindow(window);
    SDL_Quit();
}

void App::setup_theme()
{
    ImGuiStyle &style = ImGui::GetStyle();
    ImVec4 *colors = style.Colors;

    ImVec4 bg = ImVec4(0.09f, 0.10f, 0.11f, 1.00f);
    ImVec4 bg_panel = ImVec4(0.12f, 0.13f, 0.15f, 1.00f);
    ImVec4 bg_widget = ImVec4(0.16f, 0.17f, 0.19f, 1.00f);
    ImVec4 border = ImVec4(0.22f, 0.23f, 0.25f, 1.00f);
    ImVec4 text = ImVec4(0.86f, 0.87f, 0.88f, 1.00f);
    ImVec4 text_dim = ImVec4(0.55f, 0.57f, 0.60f, 1.00f);
    ImVec4 accent = ImVec4(0.20f, 0.75f, 0.85f, 1.00f);
    ImVec4 accent_hi = ImVec4(0.30f, 0.85f, 0.95f, 1.00f);

    colors[ImGuiCol_WindowBg] = bg;
    colors[ImGuiCol_ChildBg] = bg;
    colors[ImGuiCol_PopupBg] = bg_panel;
    colors[ImGuiCol_Border] = border;
    colors[ImGuiCol_FrameBg] = bg_widget;
    colors[ImGuiCol_FrameBgHovered] = ImVec4(0.20f, 0.21f, 0.23f, 1.00f);
    colors[ImGuiCol_FrameBgActive] = ImVec4(0.22f, 0.23f, 0.25f, 1.00f);
    colors[ImGuiCol_TitleBg] = bg;
    colors[ImGuiCol_TitleBgActive] = bg_panel;
    colors[ImGuiCol_TitleBgCollapsed] = bg;
    colors[ImGuiCol_MenuBarBg] = bg_panel;
    colors[ImGuiCol_ScrollbarBg] = bg;
    colors[ImGuiCol_ScrollbarGrab] = bg_widget;
    colors[ImGuiCol_ScrollbarGrabHovered] = border;
    colors[ImGuiCol_ScrollbarGrabActive] = accent;
    colors[ImGuiCol_CheckMark] = accent;
    colors[ImGuiCol_SliderGrab] = accent;
    colors[ImGuiCol_SliderGrabActive] = accent_hi;
    colors[ImGuiCol_Button] = bg_widget;
    colors[ImGuiCol_ButtonHovered] = ImVec4(0.20f, 0.21f, 0.23f, 1.00f);
    colors[ImGuiCol_ButtonActive] = accent;
    colors[ImGuiCol_Header] = bg_widget;
    colors[ImGuiCol_HeaderHovered] = ImVec4(0.20f, 0.21f, 0.23f, 1.00f);
    colors[ImGuiCol_HeaderActive] = accent;
    colors[ImGuiCol_Separator] = border;
    colors[ImGuiCol_SeparatorHovered] = accent;
    colors[ImGuiCol_SeparatorActive] = accent_hi;
    colors[ImGuiCol_ResizeGrip] = border;
    colors[ImGuiCol_ResizeGripHovered] = accent;
    colors[ImGuiCol_ResizeGripActive] = accent_hi;
    colors[ImGuiCol_Tab] = bg_panel;
    colors[ImGuiCol_TabHovered] = bg_widget;
    colors[ImGuiCol_TabActive] = bg_widget;
    colors[ImGuiCol_TabUnfocused] = bg;
    colors[ImGuiCol_TabUnfocusedActive] = bg_panel;
    colors[ImGuiCol_DockingPreview] = ImVec4(accent.x, accent.y, accent.z, 0.30f);
    colors[ImGuiCol_DockingEmptyBg] = bg;
    colors[ImGuiCol_Text] = text;
    colors[ImGuiCol_TextDisabled] = text_dim;

    style.WindowRounding = 3.0f;
    style.FrameRounding = 2.0f;
    style.PopupRounding = 3.0f;
    style.ScrollbarRounding = 2.0f;
    style.GrabRounding = 2.0f;
    style.TabRounding = 3.0f;

    style.WindowPadding = ImVec2(8, 8);
    style.FramePadding = ImVec2(6, 4);
    style.ItemSpacing = ImVec2(6, 4);
    style.ItemInnerSpacing = ImVec2(4, 4);
    style.ScrollbarSize = 12.0f;
    style.GrabMinSize = 8.0f;

    style.WindowBorderSize = 1.0f;
    style.FrameBorderSize = 0.0f;
}

void App::setup_plotTheme()
{
    ImPlot::StyleColorsDark();
    ImPlotStyle &pstyle = ImPlot::GetStyle();

    pstyle.PlotBorderSize = 1.0f;

    pstyle.Colors[ImPlotCol_FrameBg] = ImVec4(0.09f, 0.10f, 0.11f, 1.0f);
    pstyle.Colors[ImPlotCol_PlotBg] = ImVec4(0.07f, 0.08f, 0.09f, 1.0f);
    pstyle.Colors[ImPlotCol_PlotBorder] = ImVec4(0.22f, 0.23f, 0.25f, 1.0f);
    pstyle.Colors[ImPlotCol_LegendBg] = ImVec4(0.12f, 0.13f, 0.15f, 0.9f);
    pstyle.Colors[ImPlotCol_AxisGrid] = ImVec4(0.22f, 0.23f, 0.25f, 0.5f);

    static const ImVec4 telemetry_map[] = {
        ImVec4(0.20f, 0.75f, 0.85f, 1.0f),
        ImVec4(0.95f, 0.55f, 0.20f, 1.0f),
        ImVec4(0.55f, 0.85f, 0.35f, 1.0f),
        ImVec4(0.85f, 0.35f, 0.55f, 1.0f),
        ImVec4(0.75f, 0.75f, 0.30f, 1.0f),
    };
    ImPlot::AddColormap("Telemetry", telemetry_map, 5);
    pstyle.Colormap = ImPlot::GetColormapIndex("Telemetry");
}

void App::start_frame()
{
    SDL_Event event;
    while (SDL_PollEvent(&event))
    {
        ImGui_ImplSDL2_ProcessEvent(&event);
        if (event.type == SDL_QUIT)
            running = false;
    }

    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplSDL2_NewFrame();
    ImGui::NewFrame();
    ImGui::DockSpaceOverViewport(0, ImGui::GetMainViewport());
}

void App::stop_frame()
{
    ImGui::Render();
    glClearColor(0.1f, 0.1f, 0.1f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    SDL_GL_SwapWindow(window);
}

void App::control_wd(std::vector<std::string> &sockets, socketData &sock)
{
    bool chosen_socket = false;

    if (ImGui::BeginMainMenuBar())
    {
        bool menu_open = ImGui::BeginMenu("Control Panel");

        if (menu_open)
        {
            if (!control_menu_was_open)
            {
                found_sockets(sockets);
                sock.cleanup_old_sockets();
            }

            control_menu_was_open = true;

            ImGui::SeparatorText("Video Settings");
            ImGui::MenuItem("VSYNC", nullptr, &vsync_state);
            this->set_vsync_state(vsync_state);

            ImGui::SeparatorText("Workstation");

            ImGui::MenuItem("GUI Dev", nullptr, &gui_run);
            ImGui::MenuItem("PHY Dev", nullptr, &phy_run);
            ImGui::MenuItem("IP Dev", nullptr, &ip_run);

            ImGui::SeparatorText("Socket Folders");
            static std::string last_socket_path = "None";

            if (ImGui::Button("Update sockets", ImVec2(ImGui::GetContentRegionAvail().x, 0.0f)))
                found_sockets(sockets);

            if (ImGui::Button("Clear stole sockets", ImVec2(ImGui::GetContentRegionAvail().x, 0.0f)))
                sock.cleanup_old_sockets();

            if (sockets.empty())
                ImGui::Text("%s", last_socket_path.c_str());
            else
                for (int i = 0; i < sockets.size(); ++i)
                {
                    bool is_selected = (selected_socket_idx == i);
                    if (ImGui::MenuItem(sockets[i].c_str(), nullptr, is_selected))
                    {
                        selected_socket_idx = i;
                        this->choose_socket = true;
                    }
                }

            ImGui::SeparatorText("Debug");

            ImGui::MenuItem("Open debug panel", nullptr, &debug_run);

            ImGui::EndMenu();
        }
        else
            control_menu_was_open = false;
        ImGui::EndMainMenuBar();
    }
}

void App::begin_debug(Buffers &data)
{
    ImGuiIO &io = ImGui::GetIO();

    // Stats
    static StatsSnapshot snapshot{};
    static std::deque<StatsSnapshot> stats;
    static std::vector<double> cp_corr(7680 * 2);
    static std::vector<double> zc_corr(7680 * 2);
    static std::vector<DLChannel> map(7680 * 2);
    static std::vector<uint8_t> raw_stats;

    data.corr.read(cp_corr);
    data.zc.read(zc_corr);
    data.grid.read(map);

    if (data.stats.read(raw_stats) == 0)
        if (raw_stats.size() == sizeof(StatsSnapshot))
        {
            std::memcpy(&snapshot, raw_stats.data(), sizeof(StatsSnapshot));

            stats.push_back(snapshot);
            if (stats.size() > 1000)
                stats.pop_front();
        }

    run_stats_plot(stats);

    if (ImGui::Begin("Correlation"))
        begin_plot_2d<double, double>("Correlation", "CP R", "ZC R", cp_corr, zc_corr);
    ImGui::End();

    if (ImGui::Begin("Grid Map"))
        draw_grid_map(map, 14, rbs_from_fft(dsp_config_.ofdm_cfg.n_subcarriers) * 12, view);
    ImGui::End();

    if (ImGui::Begin("Debug Panel"))
    {
        ImGui::SeparatorText("GUI Stats");
        ImGui::Text("FPS: %.f (%0.3f ms)", io.Framerate, 1000.0f / io.Framerate);
        ImGui::Text("Latency  %.2f mcs | %.2f ms", lat / 1e3, lat / 1e6);

        ImGui::SeparatorText("Timing & Frequency");
        ImGui::Text("Processing time: %.2f us", snapshot.processing_time_us);
        ImGui::Text("CFO:             %.2f Hz", snapshot.cfo);

        ImGui::SeparatorText("Sync Positions");
        ImGui::Text("CP Position:     %d", snapshot.cp_pos);
        ImGui::Text("ZC Position:     %d", snapshot.zc_pos);

        ImGui::SeparatorText("Status Flags");
        ImVec4 color_yes = ImVec4(0.0f, 1.0f, 0.4f, 1.0f);
        ImVec4 color_no = ImVec4(1.0f, 0.4f, 0.4f, 1.0f);

        ImGui::Text("CP Found:        ");
        ImGui::SameLine();
        ImGui::TextColored(snapshot.cp_found ? color_yes : color_no, snapshot.cp_found ? "YES" : "NO");

        ImGui::Text("ZC Found:        ");
        ImGui::SameLine();
        ImGui::TextColored(snapshot.zc_found ? color_yes : color_no, snapshot.zc_found ? "YES" : "NO");

        ImGui::Text("Is Packet:       ");
        ImGui::SameLine();
        ImGui::TextColored(snapshot.is_packet ? color_yes : color_no, snapshot.is_packet ? "YES" : "NO");

        ImGui::Text("Prev Packet Lost:");
        ImGui::SameLine();
        ImGui::TextColored(snapshot.is_previous_packet_lost ? color_no : color_yes, snapshot.is_previous_packet_lost ? "YES" : "NO");
    }
    ImGui::End();
}

void App::run_stats_plot(const std::deque<StatsSnapshot> &stats)
{
    if (stats.empty())
        return;

    size_t size = stats.size();

    static std::vector<float> proc_time_y(size, 0.0f);
    static std::vector<float> cfo_y(size, 0.0f);
    static std::vector<float> proc_time_y_smooth(size, 0.0f);
    static std::vector<float> cfo_y_smooth(size, 0.0f);

    const float alpha = 0.01;

    proc_time_y.push_back(stats.back().processing_time_us);
    cfo_y.push_back(stats.back().cfo);

    if (proc_time_y.size() > size)
        proc_time_y.erase(proc_time_y.begin());
    if (cfo_y.size() > size)
        cfo_y.erase(cfo_y.begin());

    proc_time_y_smooth.push_back(alpha * stats.back().processing_time_us + (1.0f - alpha) * proc_time_y_smooth[proc_time_y_smooth.size() - 1]);
    cfo_y_smooth.push_back(alpha * stats.back().cfo + (1.0f - alpha) * cfo_y_smooth[cfo_y_smooth.size() - 1]);

    if (proc_time_y_smooth.size() > size)
        proc_time_y_smooth.erase(proc_time_y_smooth.begin());
    if (cfo_y_smooth.size() > size)
        cfo_y_smooth.erase(cfo_y_smooth.begin());

    if (ImGui::Begin("Signal Metrics"))
    {
        if (ImGui::BeginTabBar("MetricsTabBar"))
        {
            if (ImGui::BeginTabItem("Processing Time"))
            {
                if (ImPlot::BeginPlot("##ProcTime", ImVec2(-1, 250)))
                {
                    ImPlot::SetupAxes("Ticks", "Time (us)", ImPlotAxisFlags_None, ImPlotAxisFlags_AutoFit);
                    ImPlot::PlotLine("Time", proc_time_y.data(), static_cast<int>(size));
                    ImPlot::PlotLine("Time mean", proc_time_y_smooth.data(), static_cast<int>(size));
                    ImPlot::EndPlot();
                }
                ImGui::EndTabItem();
            }

            if (ImGui::BeginTabItem("CFO Monitor"))
            {
                if (ImPlot::BeginPlot("##CFOMonitor", ImVec2(-1, 250)))
                {
                    ImPlot::SetupAxes("Ticks", "CFO (Hz)", ImPlotAxisFlags_None, ImPlotAxisFlags_AutoFit);
                    ImPlot::PlotLine("CFO", cfo_y.data(), static_cast<int>(size));
                    ImPlot::PlotLine("CFO mean", cfo_y_smooth.data(), static_cast<int>(size));
                    ImPlot::EndPlot();
                }
                ImGui::EndTabItem();
            }

            ImGui::EndTabBar();
        }
    }
    ImGui::End();
}

void run_gui(Buffers &buf, DSP &config, std::vector<std::string> &sockets, socketData &sock, std::atomic_bool &quit)
{
    App app("SOIP", 1280, 720, config);

    while (app.is_open())
    {
        app.start_frame();
        app.control_wd(sockets, sock);

        if (app.is_chos_sock())
        {
            if (app.selected_socket_idx >= 0 && app.selected_socket_idx < sockets.size())
            {
                sock = choose_socket(sockets[app.selected_socket_idx]);
                logs::gui.info("Selected socket: {}", sockets[app.selected_socket_idx]);
            }
            app.choose_socket = false;
        }

        if (app.is_debug_run())
            app.begin_debug(buf);

        if (app.is_gui_run())
            gui_dev(app);

        if (app.is_phy_run())
            phy_dev(app, buf);

        if (app.is_ip_run())
            ip_dev(app, buf);

        if (!app.is_open())
            quit = true;

        app.stop_frame();
    }
}

socketData choose_socket(const std::string &folder_name)
{
    socketData socket(false);

    std::filesystem::path base = "/tmp/" + folder_name;
    socket.socketPath = base.string();
    socket.ip_socket = "ipc://" + (base / "ip_gui.sock").string();
    socket.phy_socket = "ipc://" + (base / "dsp_gui.sock").string();
    socket.stats_socket = "ipc://" + (base / "stats.sock").string();
    socket.control_socket = "ipc://" + (base / "control.sock").string();

    return socket;
}

void App::run_heatmap(const std::string &label, const float *data, int rows, int cols, float scale_min = -80.0f, float scale_max = -20.0f)
{
    if (ImPlot::BeginPlot(label.c_str(), ImVec2(ImGui::GetContentRegionAvail())))
    {
        ImPlot::SetupAxes("Frequency", "Row");
        double half_cols = cols / 2.0;
        ImPlotPoint bounds_min(-half_cols, 0);
        ImPlotPoint bounds_max(half_cols, rows);
        ImPlot::PlotHeatmap("##heatmap", data, rows, cols, scale_min, scale_max, nullptr, bounds_min, bounds_max);
        ImPlot::EndPlot();
    }
}

void App::init_waterfall_texture(WaterfallData &waterfall)
{
    if (waterfall.texture != 0)
        return;

    GLuint texture = 0;
    glGenTextures(1, &texture);
    waterfall.texture = static_cast<unsigned int>(texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, waterfall.fft_size, waterfall.history_rows, 0, GL_RGBA, GL_UNSIGNED_BYTE, waterfall.rgba_history.data());
    glBindTexture(GL_TEXTURE_2D, 0);

    gpu_waterfalls.push_back(&waterfall);
}

void App::rebuild_waterfall_texture(WaterfallData &waterfall, float min_db, float max_db, int colormap)
{
    if (waterfall.texture == 0)
        init_waterfall_texture(waterfall);

    if (max_db <= min_db)
        max_db = min_db + 1.0f;

    for (int row = 0; row < waterfall.history_rows; ++row)
    {
        const size_t row_offset = static_cast<size_t>(row) * waterfall.fft_size;
        for (int col = 0; col < waterfall.fft_size; ++col)
        {
            const float db = waterfall.data[row_offset + col];
            const float t = std::clamp((db - min_db) / (max_db - min_db), 0.0f, 1.0f);
            const ImVec4 color = ImPlot::SampleColormap(t, colormap);
            const size_t pixel = (row_offset + col) * 4;
            waterfall.rgba_history[pixel + 0] = static_cast<unsigned char>(color.x * 255.0f);
            waterfall.rgba_history[pixel + 1] = static_cast<unsigned char>(color.y * 255.0f);
            waterfall.rgba_history[pixel + 2] = static_cast<unsigned char>(color.z * 255.0f);
            waterfall.rgba_history[pixel + 3] = 255;
        }
    }

    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(waterfall.texture));
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, waterfall.fft_size, waterfall.history_rows, GL_RGBA, GL_UNSIGNED_BYTE, waterfall.rgba_history.data());
    glBindTexture(GL_TEXTURE_2D, 0);

    waterfall.cached_min_db = min_db;
    waterfall.cached_max_db = max_db;
    waterfall.cached_colormap = colormap;
    waterfall.uploaded_generation = waterfall.generation;
}

void App::upload_waterfall_row(WaterfallData &waterfall, float min_db, float max_db, int colormap)
{
    if (waterfall.uploaded_generation == waterfall.generation || waterfall.texture == 0)
        return;

    if (max_db <= min_db)
        max_db = min_db + 1.0f;

    const int row = (waterfall.write_row - 1 + waterfall.history_rows) % waterfall.history_rows;
    const size_t offset = static_cast<size_t>(row) * waterfall.fft_size;

    for (int col = 0; col < waterfall.fft_size; ++col)
    {
        const float db = waterfall.data[offset + col];
        const float t = std::clamp((db - min_db) / (max_db - min_db), 0.0f, 1.0f);
        const ImVec4 color = ImPlot::SampleColormap(t, colormap);
        const size_t pixel = static_cast<size_t>(col) * 4;
        waterfall.rgba_row[pixel + 0] = static_cast<unsigned char>(color.x * 255.0f);
        waterfall.rgba_row[pixel + 1] = static_cast<unsigned char>(color.y * 255.0f);
        waterfall.rgba_row[pixel + 2] = static_cast<unsigned char>(color.z * 255.0f);
        waterfall.rgba_row[pixel + 3] = 255;
    }

    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(waterfall.texture));
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, row, waterfall.fft_size, 1, GL_RGBA, GL_UNSIGNED_BYTE, waterfall.rgba_row.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    waterfall.uploaded_generation = waterfall.generation;
}

void App::run_waterfall(const std::string &label, WaterfallData &waterfall, const std::vector<std::complex<float>> &samples)
{
    static float min_db = 5.0f;
    static float max_db = 55.0f;

    static int colormap_idx = 1;
    static const char *colormap_names[] = { "Viridis", "Plasma", "Hot", "Cool", "Pink", "Jet" };
    static const int colormap_values[] = {
        ImPlotColormap_Viridis, ImPlotColormap_Plasma, ImPlotColormap_Hot,
        ImPlotColormap_Cool, ImPlotColormap_Pink, ImPlotColormap_Jet
    };

    if (ImGui::CollapsingHeader("Waterfall Settings"))
    {
        ImGui::Text("FFT Size: %d", waterfall.fft_size);
        ImGui::Text("History: %d rows", waterfall.history_rows);
        ImGui::SliderInt("Update Rate(ms)", &waterfall.update_interval_ms, 1, 100);
        ImGui::SliderFloat("Min dB", &min_db, -200.0f, 200.0f);
        ImGui::SliderFloat("Max dB", &max_db, -200.0f, 200.0f);
        ImGui::Combo("Colormap", &colormap_idx, colormap_names, IM_ARRAYSIZE(colormap_names));
    }

    waterfall.process_samples(samples);
    const int colormap = colormap_values[std::clamp(colormap_idx, 0, 5)];

    if (waterfall.texture == 0)
        init_waterfall_texture(waterfall);

    const bool color_settings_changed = waterfall.cached_min_db != min_db || waterfall.cached_max_db != max_db || waterfall.cached_colormap != colormap;

    if (color_settings_changed)
        rebuild_waterfall_texture(waterfall, min_db, max_db, colormap);
    else
        upload_waterfall_row(waterfall, min_db, max_db, colormap);

    const ImVec2 available = ImGui::GetContentRegionAvail();
    if (available.x <= 0.0f || available.y <= 0.0f)
        return;

    const int first_rows = waterfall.history_rows - waterfall.write_row;
    const int second_rows = waterfall.write_row;
    const float total_rows = static_cast<float>(waterfall.history_rows);
    const float split_v = static_cast<float>(waterfall.write_row) / total_rows;
    const ImTextureID texture_id = (ImTextureID)(intptr_t)waterfall.texture;

    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));

    if (first_rows > 0)
    {
        const float h = available.y * static_cast<float>(first_rows) / total_rows;

        ImGui::Image(
            texture_id,
            ImVec2(available.x, h),
            ImVec2(0.0f, split_v),
            ImVec2(1.0f, 1.0f)
        );
    }

    if (second_rows > 0)
    {
        const float h = available.y * static_cast<float>(second_rows) / total_rows;

        ImGui::Image(
            texture_id,
            ImVec2(available.x, h),
            ImVec2(0.0f, 0.0f),
            ImVec2(1.0f, split_v)
        );
    }

    ImGui::PopStyleVar();
}

WaterfallData::WaterfallData(int fft_sz, int rows)
    : fft_size(std::max(1, fft_sz)),
      history_rows(std::max(1, rows)),
      update_interval_ms(15)
{
    data.assign(static_cast<size_t>(fft_size) * history_rows, -200.0f);
    window.resize(fft_size);
    local_max_db.assign(fft_size, -200.0f);
    rgba_row.resize(static_cast<size_t>(fft_size) * 4, 0);
    rgba_history.resize(static_cast<size_t>(fft_size) * history_rows * 4, 0);

    for (int i = 0; i < fft_size; ++i)
    {
        window[i] = (fft_size > 1)
                        ? 0.5f * (1.0f - std::cos(2.0f * M_PIf * i / (fft_size - 1)))
                        : 1.0f;
    }

    fft_in = fftwf_alloc_complex(fft_size);
    fft_out = fftwf_alloc_complex(fft_size);
    if (fft_in == nullptr || fft_out == nullptr)
        throw std::bad_alloc();

    fft_plan = fftwf_plan_dft_1d(fft_size, fft_in, fft_out, FFTW_FORWARD, FFTW_MEASURE);
    if (fft_plan == nullptr)
    {
        fftwf_free(fft_in);
        fftwf_free(fft_out);
        fft_in = nullptr;
        fft_out = nullptr;
        throw std::runtime_error("Failed to create FFTW plan for Waterfall");
    }
    last_update = std::chrono::steady_clock::now();
}

WaterfallData::~WaterfallData()
{
    if (fft_plan != nullptr)
        fftwf_destroy_plan(fft_plan);
    if (fft_in != nullptr)
        fftwf_free(fft_in);
    if (fft_out != nullptr)
        fftwf_free(fft_out);
}

void WaterfallData::process_samples(const std::vector<std::complex<float>> &samples)
{
    if (samples.size() < static_cast<size_t>(fft_size) || fft_plan == nullptr)
        return;

    for (int i = 0; i < fft_size; ++i)
    {
        const std::complex<float> windowed = samples[static_cast<size_t>(i)] * window[i];
        fft_in[i][0] = windowed.real();
        fft_in[i][1] = windowed.imag();
    }
    fftwf_execute(fft_plan);

    const float norm = 1.0f / static_cast<float>(fft_size);
    const float norm_sq = norm * norm;
    const int half = fft_size / 2;
    for (int i = 0; i < fft_size; ++i)
    {
        const int idx = (i + half) % fft_size;
        const float re = fft_out[idx][0];
        const float im = fft_out[idx][1];
        const float db = 10.0f * std::log10(norm_sq * (re * re + im * im) + 1.0e-12f);
        local_max_db[static_cast<size_t>(i)] = std::max(local_max_db[static_cast<size_t>(i)], db);
    }

    const auto now = std::chrono::steady_clock::now();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_update);
    if (elapsed.count() < update_interval_ms)
        return;

    last_update = now;
    const size_t offset = static_cast<size_t>(write_row) * fft_size;
    std::memcpy(data.data() + offset, local_max_db.data(), static_cast<size_t>(fft_size) * sizeof(float));
    std::fill(local_max_db.begin(), local_max_db.end(), -200.0f);
    write_row = (write_row + 1) % history_rows;
    ++generation;
}
