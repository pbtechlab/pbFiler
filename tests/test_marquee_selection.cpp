#include "marquee.h"
#include "model/file_list_model.h"
#include "ui/lazy_rows.h"
#include <slint-platform.h>

#include <chrono>
#include <array>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace {
// This backend has no native window and never sends input to the desktop.
class HeadlessWindow : public slint::platform::WindowAdapter {
public:
    slint::platform::SoftwareRenderer renderer_{
        slint::platform::SoftwareRenderer::RepaintBufferType::NewBuffer};
    slint::platform::AbstractRenderer &renderer() override { return renderer_; }
    slint::PhysicalSize size() override { return slint::PhysicalSize({600, 300}); }
    void set_size(slint::PhysicalSize size) override
    {
        window().dispatch_resize_event(slint::LogicalSize({float(size.width), float(size.height)}));
    }
};

HeadlessWindow *headless;
std::string clipboard;
class HeadlessPlatform : public slint::platform::Platform {
    void set_clipboard_text(const slint::SharedString &text, Clipboard) override
    {
        clipboard = std::string(text);
    }
    std::optional<slint::SharedString> clipboard_text(Clipboard) override
    {
        return slint::SharedString(clipboard);
    }
    std::unique_ptr<slint::platform::WindowAdapter> create_window_adapter() override
    {
        auto result = std::make_unique<HeadlessWindow>();
        headless = result.get();
        return result;
    }
};

void check(bool condition, const char *message)
{
    if (!condition) throw std::runtime_error(message);
}
}

int main(int argc, char **argv)
{
    try {
        slint::platform::set_platform(std::make_unique<HeadlessPlatform>());
        auto ui = MarqueeTest::create();
        ui->global<Metrics>().set_row_height(40);
        pbfiler::FileListModel files;
        std::vector<pbfiler::FileEntry> entries(4);
        const char *names[]{"A very long folder name for marquee selection", "b",
                            "C日本語の長いファイル名で範囲選択を確認します.txt", "d"};
        std::vector<FileRow> rows;
        for (int i = 0; i < 4; ++i) {
            entries[i].name = names[i];
            entries[i].path = "entry-" + std::to_string(i);
            entries[i].directory = i == 0;
            FileRow row{};
            row.name = names[i];
            row.directory = i == 0;
            rows.push_back(row);
        }
        files.set_entries(entries);
        auto row_model = std::make_shared<slint::VectorModel<FileRow>>(rows);
        PaneData pane{};
        pane.rows = row_model;
        pane.columns = std::make_shared<slint::VectorModel<ColumnInfo>>(
            std::vector<ColumnInfo>{{"name", "Name", 400, true, -1},
                                    {"size", "Size", 200, true, -1}});
        ui->set_pane(pane);
        auto sync = [&] {
            for (std::size_t i = 0; i < rows.size(); ++i) {
                rows[i].selected = files.is_selected(i);
                row_model->set_row_data(i, rows[i]);
            }
        };
        slint::Timer publish;
        auto &bridge = ui->global<AppBridge>();
        bridge.on_marquee_begin([&](int, bool additive) {
            publish.stop();
            files.begin_marquee_selection(additive);
            sync();
        });
        bridge.on_marquee_item([&](int, int row, bool hit) {
            if (files.update_marquee_selection(row, hit) && !publish.running()) {
                publish.start(slint::TimerMode::SingleShot,
                              std::chrono::milliseconds(16), sync);
            }
        });
        bridge.on_marquee_end([&](int) {
            publish.stop();
            files.end_marquee_selection();
            sync();
        });
        ui->show();
        ui->window().dispatch_resize_event(slint::LogicalSize({600, 300}));
        std::vector<slint::Rgb8Pixel> pixels(600 * 300);
        auto pump = [&] {
            for (int i = 0; i < 12; ++i) {
                slint::platform::update_timers_and_animations();
                headless->renderer_.render(pixels, 600);
                std::this_thread::sleep_for(std::chrono::milliseconds(3));
            }
        };
        auto &window = ui->window();
        auto press = [&](float x, float y) {
            window.dispatch_pointer_move_event(slint::LogicalPosition({x, y}));
            window.dispatch_pointer_press_event(slint::LogicalPosition({x, y}), slint::PointerEventButton::Left);
            pump();
        };
        auto move = [&](float x, float y) {
            window.dispatch_pointer_move_event(slint::LogicalPosition({x, y}));
            pump();
        };
        auto release = [&](float x, float y) {
            window.dispatch_pointer_release_event(slint::LogicalPosition({x, y}), slint::PointerEventButton::Left);
            pump();
        };
        pump();
        auto row_center = [&](int row) {
            return ui->invoke_drop_row_y(row) + ui->invoke_drop_row_height() / 2;
        };
        // Drops target visible label bounds; the rest of a row is the current
        // folder, including icons, metadata, and the gap after a short name.
        const auto folder_hit = ui->invoke_file_hit(35, row_center(0));
        check(folder_hit.row == 0 && folder_hit.target_width < 400
              && folder_hit.target_height < 32,
              "folder drop target is not restricted to the name");
        check(ui->invoke_file_hit(28, row_center(1)).row == 1,
              "short filename is not a drop target");
        check(ui->invoke_file_hit(180, row_center(1)).row == -1
              && ui->invoke_file_hit(550, row_center(0)).row == -1
              && ui->invoke_file_hit(12, row_center(0)).row == -1
              && ui->invoke_file_hit(35, ui->invoke_drop_row_y(0) + 1).row == -1,
              "row whitespace, metadata, icon, or vertical padding captured a drop");
        const auto japanese_hit = ui->invoke_file_hit(180, row_center(2));
        check(japanese_hit.row == 2, "Unicode filename drop target was missed");
        check(ui->invoke_file_hit(folder_hit.target_x + folder_hit.target_width, row_center(0)).row == -1,
              "the right edge of a filename accepted the adjacent blank space");
        if (argc > 1) {
            bridge.set_native_drop_visible(true);
            bridge.set_native_drop_tab(-1);
            bridge.set_native_drop_pane(0);
            bridge.set_native_drop_row(1);
            pump();
            std::ofstream image(std::string(argv[1]) + ".drop-name.ppm", std::ios::binary);
            image << "P6\n600 300\n255\n";
            image.write(reinterpret_cast<const char *>(pixels.data()), pixels.size() * 3);
            bridge.set_native_drop_visible(false);
        }
        press(399, 180);
        move(395, 40);
        check(files.selected_count() == 0, "blank name-column space selected rows");
        release(395, 40);
        press(220, 180);
        move(180, 40);
        check(files.selected_count() == 2 && files.is_selected(0) && files.is_selected(2),
              "name lengths did not produce disjoint marquee hits");
        move(28, 40);
        check(files.selected_count() == 4, "expanding onto short names missed them");
        move(180, 40);
        check(files.selected_count() == 2 && !files.is_selected(1) && !files.is_selected(3),
              "shrinking horizontally within the same rows retained short names");
        release(180, 40);
        check(files.selected_count() == 2, "release differed from live marquee selection");
        if (argc > 1) {
            std::ofstream image(argv[1], std::ios::binary);
            image << "P6\n600 300\n255\n";
            image.write(reinterpret_cast<const char *>(pixels.data()), pixels.size() * 3);
        }
        press(20, 180);
        move(4, 40);
        check(files.selected_count() == 0, "icon-only overlap selected names");
        release(4, 40);
        press(350, 31);
        move(28, 33);
        check(files.selected_count() == 0, "vertical row padding selected a name");
        release(28, 33);
        press(50, 180);
        move(36, 40);
        check(files.selected_count() == 2 && files.is_selected(0) && files.is_selected(2),
              "the gap after short names did not respect actual text widths");
        release(36, 40);
        press(24, 180);
        move(28, 40);
        check(files.selected_count() == 4, "the left edge of visible name text was missed");
        release(28, 40);
        press(350, 180);
        move(310, 40);
        release(180, 40);
        check(files.selected_count() == 2,
              "the final release position did not update name intersections");
        window.dispatch_key_press_event(slint::platform::key_codes::Control);
        press(350, 180);
        move(28, 40);
        check(files.selected_count() == 4, "Ctrl marquee did not add intersecting names");
        move(310, 40);
        check(files.selected_count() == 2 && files.is_selected(0) && files.is_selected(2),
              "Ctrl marquee shrink did not restore the original selection");
        release(310, 40);
        window.dispatch_key_release_event(slint::platform::key_codes::Control);
        pane.columns = std::make_shared<slint::VectorModel<ColumnInfo>>(
            std::vector<ColumnInfo>{{"name", "Name", 400, true, -1},
                                    {"size", "Size", 520, true, -1}});
        ui->set_pane(pane);
        pump();
        float viewport_x = 0;
        bridge.on_file_viewport([&](int, slint::SharedString, float x, float) { viewport_x = x; });
        press(15, 180);
        move(598, 45);
        for (int i = 0; i < 16 && viewport_x > -320; ++i) pump();
        check(viewport_x == -320, "holding the right edge did not reach the horizontal limit");
        check(files.is_selected(1), "scrolling a selected short name offscreen lost its selection");
        window.dispatch_pointer_move_event(slint::LogicalPosition({2, 45}));
        for (int i = 0; i < 100 && viewport_x == -320; ++i) {
            slint::platform::update_timers_and_animations();
            headless->renderer_.render(pixels, 600);
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
        check(viewport_x > -320 && viewport_x < 0, "holding the left edge did not reverse scrolling");
        release(2, 45);
        const auto released_x = viewport_x;
        pump();
        check(viewport_x == released_x, "horizontal auto-scroll continued after release");
        pane.scroll_x = 0;
        ++pane.view_token;
        pane.columns = std::make_shared<slint::VectorModel<ColumnInfo>>(
            std::vector<ColumnInfo>{{"size", "Size", 200, true, -1},
                                    {"name", "Name", 400, true, -1}});
        ui->set_pane(pane);
        pump();
        check(ui->invoke_file_hit(235, row_center(0)).row == 0
              && ui->invoke_file_hit(35, row_center(0)).row == -1
              && ui->invoke_file_hit(380, row_center(1)).row == -1,
              "drop geometry did not follow the reordered name column");
        pane.columns = std::make_shared<slint::VectorModel<ColumnInfo>>(
            std::vector<ColumnInfo>{{"size", "Size", 200, true, -1},
                                    {"name", "Name", 500, true, -1}});
        pane.scroll_x = -100;
        ++pane.view_token;
        ui->set_pane(pane);
        pump();
        check(ui->invoke_file_hit(135, row_center(0)).row == 0
              && ui->invoke_file_hit(35, row_center(0)).row == -1
              && ui->invoke_file_hit(280, row_center(1)).row == -1,
              "horizontal scrolling broke name-only drop targets");
        pane.scroll_x = 0;
        pane.columns = std::make_shared<slint::VectorModel<ColumnInfo>>(
            std::vector<ColumnInfo>{{"size", "Size", 200, true, -1},
                                    {"name", "Name", 400, true, -1}});
        ++pane.view_token;
        ui->set_pane(pane);
        pump();
        press(550, 180);
        move(350, 40);
        if (argc > 1) {
            std::ofstream image(std::string(argv[1]) + ".reordered.ppm", std::ios::binary);
            image << "P6\n600 300\n255\n";
            image.write(reinterpret_cast<const char *>(pixels.data()), pixels.size() * 3);
        }
        check(files.selected_count() == 2 && files.is_selected(0) && files.is_selected(2),
              "moving the name column broke name intersections");
        release(350, 40);
        entries.clear();
        rows.clear();
        for (int i = 0; i < 40; ++i) {
            const auto prefix = (i < 10 ? "0" : "") + std::to_string(i);
            pbfiler::FileEntry entry;
            entry.name = prefix + (i % 2 == 0 ? " a long name for scrolled selection" : "s");
            entry.path = "scroll-entry-" + std::to_string(i);
            entries.push_back(entry);
            FileRow row{};
            row.name = entry.name;
            rows.push_back(row);
        }
        files.set_entries(entries);
        row_model = std::make_shared<slint::VectorModel<FileRow>>(rows);
        pane.rows = row_model;
        pane.address = "scrolled-fixture";
        pane.columns = std::make_shared<slint::VectorModel<ColumnInfo>>(
            std::vector<ColumnInfo>{{"name", "Name", 400, true, -1},
                                    {"size", "Size", 200, true, -1}});
        ui->set_pane(pane);
        pump();
        for (int i = 0; i < 10; ++i) ui->invoke_scroll_down();
        pump();
        check(ui->invoke_drop_row_y(0) < 0
              && ui->invoke_drop_row_height() == 32,
              "native drop outline did not track the scrolled row geometry");
        for (int row = 0; row < 40; ++row) {
            const auto y = row_center(row);
            if (y > 70 && y < 240) {
                check(ui->invoke_file_hit(35, y).row == row
                      && ui->invoke_file_hit(550, y).row == -1,
                      "virtualized row drop targets lost their name bounds");
            }
        }
        press(550, 260);
        move(180, 40);
        check(files.selected_count() > 0, "scrolled names were not selectable");
        for (std::size_t i = 0; i < rows.size(); ++i) {
            check(!files.is_selected(i) || (i >= 5 && i % 2 == 0),
                  "virtualized rows used stale or full-row marquee geometry");
        }
        release(180, 40);
        pane.scroll_y = 0;
        ++pane.view_token;
        ui->set_pane(pane);
        pump();
        const auto auto_scroll_start = ui->invoke_drop_row_y(0);
        press(550, 150);
        move(180, 298);
        for (int i = 0; i < 8; ++i) pump();
        const auto auto_scroll_held = ui->invoke_drop_row_y(0);
        check(auto_scroll_held < auto_scroll_start - 100,
              "marquee did not auto-scroll at the bottom edge");
        check(files.selected_count() >= 8 && files.is_selected(8),
              "auto-scrolling marquee did not extend into offscreen rows");
        release(180, 298);
        const auto auto_scroll_released = ui->invoke_drop_row_y(0);
        for (int i = 0; i < 4; ++i) pump();
        check(ui->invoke_drop_row_y(0) == auto_scroll_released,
              "marquee auto-scroll continued after pointer release");
        const auto auto_scroll_top_start = ui->invoke_drop_row_y(0);
        press(550, 150);
        move(180, 31);
        for (int i = 0; i < 6; ++i) pump();
        const auto auto_scroll_top_held = ui->invoke_drop_row_y(0);
        check(auto_scroll_top_held > auto_scroll_top_start + 100,
              "marquee did not auto-scroll at the top edge");
        check(files.selected_count() >= 6,
              "upward auto-scrolling marquee did not extend into offscreen rows");
        release(180, 31);
        const auto auto_scroll_top_released = ui->invoke_drop_row_y(0);
        for (int i = 0; i < 4; ++i) pump();
        check(ui->invoke_drop_row_y(0) == auto_scroll_top_released,
              "upward marquee auto-scroll continued after pointer release");
        // Exercise the real source TouchArea without starting an OS drag loop.
        // Movement below the threshold and drags from metadata must not launch it.
        pbfiler::LazyRowsModel<FileRow> streamed_rows([](std::size_t row) {
            FileRow value;
            value.name = "Streamed " + std::to_string(row);
            return value;
        });
        streamed_rows.refresh(2, 1);
        streamed_rows.set_refresh_deferred(true);
        streamed_rows.refresh(3, 2);
        check(streamed_rows.row_count() == 2,
              "network batch replaced rows while a pointer interaction was active");
        streamed_rows.set_refresh_deferred(false);
        check(streamed_rows.row_count() == 3,
              "deferred network rows were not published after pointer release");
        pane.address = "drag-source-fixture";
        pane.rename_row = -1;
        rows.assign(2, FileRow{});
        rows[0].name = "Target folder";
        rows[0].path = "drag-target-folder";
        rows[0].directory = true;
        rows[0].selected = true;
        rows[0].focused = true;
        rows[1].name = "Source file.txt";
        rows[1].path = "drag-source-file";
        auto drag_rows = std::make_shared<pbfiler::LazyRowsModel<FileRow>>(
            [&rows](std::size_t row) { return rows.at(row); });
        drag_rows->refresh(rows.size(), 1);
        pane.rows = drag_rows;
        ui->set_pane(pane);
        int drag_count = 0, drag_row = -1;
        bool right_drag = false;
        bridge.on_file_pointer_active([&](int pane_index, slint::SharedString identity) {
            check(pane_index == 0, "pointer interaction uses the source pane");
            drag_rows->set_refresh_deferred(!identity.empty());
        });
        bridge.on_file_drag_start([&](int pane_index, int row, bool right) {
            check(pane_index == 0, "drag uses the source pane");
            ++drag_count; drag_row = row; right_drag = right;
            // The controller transfers ownership to the native drag loop at
            // this point and then publishes any queued network scan batch.
            drag_rows->set_refresh_deferred(false);
        });
        pump();
        const auto pixel_at = [&](int x, int y) {
            const auto &pixel = pixels[static_cast<std::size_t>(y * 600 + x)];
            return std::array{pixel.r, pixel.g, pixel.b};
        };
        int row_press_count = 0, row_release_count = 0;
        bridge.on_row_click([&](int pane_index, int row, bool, bool, bool,
                                float, float, bool) {
            check(pane_index == 0 && row == 1, "row press targeted the wrong item");
            ++row_press_count;
        });
        bridge.on_row_release([&](int pane_index, int row, bool, bool, bool) {
            check(pane_index == 0 && row == 1, "row release targeted the wrong item");
            ++row_release_count;
        });
        window.dispatch_pointer_move_event(slint::LogicalPosition({50, 90}));
        pump();
        const auto hovered_pixel = pixel_at(24, 80);
        rows[1].size = "refreshed while hovered";
        drag_rows->invalidate_row(1);
        pump();
        check(pixel_at(24, 80) == hovered_pixel,
              "refreshing a hovered row flickered its highlight");
        ++pane.view_token;
        ui->set_pane(pane);
        pump();
        check(pixel_at(24, 80) == hovered_pixel,
              "refreshing the current directory cleared hover under a stationary pointer");
        const auto old_focus_border = pixel_at(3, 48);
        const auto blank_row_background = pixel_at(500, 48);
        check(old_focus_border != blank_row_background, "previous focus frame missing from fixture");
        press(50, 90);
        check(pixel_at(3, 48) == blank_row_background,
              "previous row retained its focus frame while the next row was pressed");
        check(row_press_count == 1 && row_release_count == 0,
              "file selection waited for pointer release");
        check(pixel_at(24, 80) != hovered_pixel,
              "pressed file did not show selected styling immediately");
        release(50, 90);
        check(row_release_count == 1, "file release callback was lost");
        press(50, 90);
        rows.push_back(FileRow{});
        rows.back().name = "Streamed during pointer hold.txt";
        drag_rows->refresh(rows.size(), 2);
        check(drag_rows->row_count() == 2,
              "network scan reset the row delegate before drag movement");
        move(52, 91);
        check(drag_count == 0, "small pointer movement started a file drag");
        move(70, 90);
        check(drag_count == 1 && drag_row == 1 && !right_drag,
              "left drag did not reach native file-drag-start");
        release(70, 90);
        window.dispatch_pointer_move_event(slint::LogicalPosition({50, 90}));
        window.dispatch_pointer_press_event(slint::LogicalPosition({50, 90}), slint::PointerEventButton::Right);
        pump(); move(70, 90);
        check(drag_count == 2 && drag_row == 1 && right_drag,
              "right drag did not preserve the initiating button");
        window.dispatch_pointer_release_event(slint::LogicalPosition({70, 90}), slint::PointerEventButton::Right);
        pump();
        press(550, 90); move(560, 110); release(560, 110);
        check(drag_count == 2, "metadata/blank-space drag started a file drag");
        // Construct the real conditional rename delegate, as delayed click/F2
        // does. Focus must not re-enter ListView while it creates delegates.
        std::string submitted;
        bridge.on_rename_submit([&](int, int, slint::SharedString value) {
            submitted = std::string(value);
            return true;
        });
        pane.rename_row = 1;
        pane.rename_name = "Source file.txt";
        pane.rename_select_length = 11;
        pane.rename_token = 1;
        ui->set_pane(pane);
        pump();
        int row_menus = 0, edit_menus = 0;
        std::string command;
        bridge.on_row_context([&](int, int, bool) { ++row_menus; });
        bridge.on_rename_edit_menu([&] {
            ++edit_menus;
            return slint::SharedString(command);
        });
        const auto edit_menu = [&](std::string action, float y) {
            command = std::move(action);
            const auto previous = edit_menus;
            const slint::LogicalPosition pos({50, y});
            window.dispatch_pointer_move_event(pos);
            window.dispatch_pointer_press_event(pos, slint::PointerEventButton::Right);
            pump();
            window.dispatch_pointer_release_event(pos, slint::PointerEventButton::Right);
            pump();
            check(submitted.empty(), "right click submitted the inline rename");
            check(row_menus == 0 && edit_menus == previous + 1, "wrong menu during rename");
        };
        edit_menu("", 78);
        edit_menu("action.copy", 78);
        check(clipboard == "Source file", "copy lost the selected filename stem");
        window.dispatch_key_press_event("Renamed");
        window.dispatch_key_release_event("Renamed");
        window.dispatch_key_press_event(slint::platform::key_codes::Return);
        window.dispatch_key_release_event(slint::platform::key_codes::Return);
        pump();
        check(submitted == "Renamed.txt", "inline rename did not focus/select the filename stem");
        submitted.clear();
        pane.rename_row = 0;
        pane.rename_name = "Target folder";
        pane.rename_select_length = 13;
        ++pane.rename_token;
        ui->set_pane(pane);
        pump();
        edit_menu("action.cut", 46);
        check(clipboard == "Target folder", "cut lost the selected folder name");
        clipboard = "New folder";
        edit_menu("action.paste", 46);
        window.dispatch_key_press_event(slint::platform::key_codes::Return);
        window.dispatch_key_release_event(slint::platform::key_codes::Return);
        pump();
        check(submitted == "New folder", "paste did not stay in the folder editor");
        pane.rename_row = -1;
        ui->set_pane(pane);
        pump();
        // Two tabs may show the same folder but own different viewports.
        // Restore both axes after the virtual model has changed size.
        rows.assign(120, FileRow{});
        for (auto &row : rows) row.name = "Viewport item";
        pane.rows = std::make_shared<slint::VectorModel<FileRow>>(rows);
        pane.address = "shared-folder";
        pane.address_tab_id = "first";
        pane.scroll_y = -1600;
        pane.scroll_x = -50;
        ++pane.view_token;
        ui->set_pane(pane);
        pump();
        const auto before_switch = ui->invoke_drop_row_y(50);
        check(before_switch >= 0 && before_switch < 100, "saved tab viewport was not restored");
        const auto first_tab = pane;
        pane.address_tab_id = "second";
        pane.scroll_x = pane.scroll_y = 0;
        pane.rows = std::make_shared<slint::VectorModel<FileRow>>(std::vector<FileRow>(1));
        ui->set_pane(pane);
        pump();
        pane = first_tab;
        ui->set_pane(pane);
        pump();
        check(ui->invoke_drop_row_y(50) == before_switch,
              "switching via a short same-folder tab lost the scroll position");
        std::string received_key;
        bridge.on_key([&](int, slint::SharedString key, bool, bool, bool) {
            received_key = std::string(key);
            return true;
        });
        window.dispatch_key_press_event(slint::platform::key_codes::Return);
        window.dispatch_key_release_event(slint::platform::key_codes::Return);
        check(received_key == std::string(slint::SharedString(slint::platform::key_codes::Return)),
              "Enter did not reach the file list after changing tabs");
        pane.focus_row = 110;
        ++pane.reveal_token;
        ui->set_pane(pane);
        pump();
        check(ui->invoke_drop_row_y(110) >= 0 && ui->invoke_drop_row_y(110) < 300,
              "keyboard navigation did not reveal its item");
        // Creation can occur before a tab restoration timer finishes. Its
        // reveal and editor must take priority over the earlier viewport.
        rows.push_back(FileRow{});
        rows.back().name = "Fresh.txt";
        pane.rows = std::make_shared<slint::VectorModel<FileRow>>(rows);
        ++pane.view_token;
        ++pane.reveal_token;
        pane.focus_row = pane.rename_row = 120;
        pane.rename_name = "Fresh.txt";
        pane.rename_select_length = 5;
        ++pane.rename_token;
        submitted.clear();
        ui->set_pane(pane);
        pump();
        window.dispatch_key_press_event("Created");
        window.dispatch_key_release_event("Created");
        window.dispatch_key_press_event(slint::platform::key_codes::Return);
        window.dispatch_key_release_event(slint::platform::key_codes::Return);
        pump();
        check(submitted == "Created.txt", "tab restoration displaced the newly created item's editor");
        ui->global<Metrics>().set_row_height(28);
        std::vector<FileRow> many(233);
        for (int i = 0; i < 233; ++i) many[i].name = "Item " + std::to_string(i);
        pane.rows = std::make_shared<slint::VectorModel<FileRow>>(many);
        pane.address = "scrollbar-investigation";
        pane.scroll_y = pane.scroll_x = 0;
        ++pane.view_token;
        pane.focus_row = pane.rename_row = -1;
        pane.columns = std::make_shared<slint::VectorModel<ColumnInfo>>(
            std::vector<ColumnInfo>{{"name", "Name", 600, true, -1},
                                    {"size", "Size", 200, true, -1}});
        int rename_click_cancels = 0;
        bridge.on_rename_click_cancel([&] { ++rename_click_cancels; });
        pane.scroll_y = -420;
        ++pane.view_token;
        ui->set_pane(pane);
        pump();
        check(rename_click_cancels == 0,
              "programmatic viewport restoration cancelled delayed rename");
        for (int height : {271, 287, 300}) {
            ui->set_list_height(float(height));
            ++pane.view_token;
            ui->set_pane(pane);
            pump();
            press(594, 40);
            move(594, 299);
            release(594, 299);
            check(ui->invoke_drop_row_y(232) + ui->invoke_drop_row_height()
                      <= ui->invoke_visible_bottom() + 0.1f,
                  "dragging the scrollbar to the end clips the last row");
            check(ui->invoke_drop_row_y(232) >= 30,
                  "dragging the scrollbar did not reach the last row");
            if (argc > 1) {
                std::ofstream image(std::string(argv[1]) + ".thumb-" + std::to_string(height) + ".ppm", std::ios::binary);
                image << "P6\n600 300\n255\n";
                image.write(reinterpret_cast<const char *>(pixels.data()), pixels.size() * 3);
            }
            rename_click_cancels = 0;
            window.dispatch_pointer_scroll_event(slint::LogicalPosition({300, 150}), 0, 120);
            pump();
            check(rename_click_cancels > 0,
                  "user scrolling did not cancel delayed rename");
            check(ui->invoke_drop_row_y(232) > ui->invoke_visible_bottom(),
                  "scrolling upward from the end did not move the list");
        }
        std::vector<FileRow> volume_rows(3);
        volume_rows[0].name = "System (C:)";
        volume_rows[0].directory = volume_rows[0].volume = true;
        volume_rows[0].volume_kind = "Local";
        volume_rows[0].volume_summary = "237 GB free of 953 GB";
        volume_rows[0].volume_used_ratio = 0.751f;
        volume_rows[0].selected = true;
        volume_rows[1].name = "Projects (D:)";
        volume_rows[1].directory = volume_rows[1].volume = true;
        volume_rows[1].volume_kind = "Local";
        volume_rows[1].volume_summary = "1.2 TB free of 1.8 TB";
        volume_rows[1].volume_used_ratio = 0.333f;
        volume_rows[2].name = "Archive";
        volume_rows[2].directory = volume_rows[2].volume = true;
        volume_rows[2].volume_kind = "External";
        volume_rows[2].volume_summary = "Capacity unavailable";
        volume_rows[2].volume_used_ratio = -1.0f;
        pane.rows = std::make_shared<slint::VectorModel<FileRow>>(volume_rows);
        pane.columns = std::make_shared<slint::VectorModel<ColumnInfo>>(
            std::vector<ColumnInfo>{{"name", "Name", 600, true, -1}});
        pane.volume_overview = true;
        pane.scroll_x = pane.scroll_y = 0;
        ++pane.view_token;
        ui->set_list_height(300);
        ui->set_pane(pane);
        pump();
        check(ui->invoke_drop_row_height() >= 74
              && ui->invoke_file_hit(550, 64).row == 0
              && ui->invoke_file_hit(550, 138).row == 1,
              "volume overview did not expose full graphical drive rows");
        if (argc > 1) {
            std::ofstream image(std::string(argv[1]) + ".volumes.ppm", std::ios::binary);
            image << "P6\n600 300\n255\n";
            image.write(reinterpret_cast<const char *>(pixels.data()), pixels.size() * 3);
        }

        auto tab_ui = TabDropTest::create();
        tab_ui->global<Metrics>().set_row_height(40);
        auto &tab_bridge = tab_ui->global<AppBridge>();
        tab_bridge.set_tab_width_mode("content");
        tab_bridge.set_tab_overflow_mode("scroll");
        std::vector<TabInfo> tabs(3);
        float offset = 0;
        const float widths[]{100, 240, 120};
        for (int i = 0; i < 3; ++i) {
            tabs[i].title = "Tab";
            tabs[i].content_width = widths[i];
            tabs[i].offset_px = offset;
            tabs[i].active = i == 0;
            offset += widths[i];
        }
        tab_bridge.on_tab_drop_index([&](int, float x) {
            for (std::size_t i = 0; i < tabs.size(); ++i)
                if (x >= tabs[i].offset_px && x < tabs[i].offset_px + tabs[i].content_width)
                    return static_cast<int>(i);
            return -1;
        });
        PaneData tab_pane{};
        tab_pane.tabs = std::make_shared<slint::VectorModel<TabInfo>>(tabs);
        tab_pane.tabs_content_width = offset;
        tab_ui->set_pane(tab_pane);
        tab_ui->show();
        tab_ui->window().dispatch_resize_event(slint::LogicalSize({600, 300}));
        pump();
        check(tab_ui->invoke_tab_hit(99, 20).tab_index == 0
              && tab_ui->invoke_tab_hit(100, 20).tab_index == 1
              && tab_ui->invoke_tab_hit(339, 20).tab_index == 1
              && tab_ui->invoke_tab_hit(340, 20).tab_index == 2,
              "file drop tab hit ignores individual title widths");
        check(!tab_ui->invoke_tab_hit(500, 20).valid
              && !tab_ui->invoke_tab_hit(590, 20).valid
              && !tab_ui->invoke_tab_hit(-1, 20).valid
              && !tab_ui->invoke_tab_hit(20, 45).valid,
              "file drop tab hit claims blank space, new-tab button or clipped area");
        tabs.resize(8);
        offset = 0;
        for (int i = 0; i < 8; ++i) {
            tabs[i].title = "Tab";
            tabs[i].content_width = 120;
            tabs[i].offset_px = offset;
            tabs[i].active = i == 7;
            offset += 120;
        }
        tab_pane.tabs = std::make_shared<slint::VectorModel<TabInfo>>(tabs);
        tab_pane.tabs_content_width = offset;
        tab_ui->set_pane(tab_pane);
        pump();
        const auto scrolled = tab_ui->invoke_tab_hit(550, 20);
        check(scrolled.valid && scrolled.tab && scrolled.tab_index == 7,
              "file drop tab hit loses the horizontal viewport offset");
        tabs[7].active = false;
        tabs[0].active = true;
        tab_pane.tabs = std::make_shared<slint::VectorModel<TabInfo>>(tabs);
        tab_ui->set_pane(tab_pane);
        pump();
        tab_bridge.set_tab_width_mode("fixed");
        tab_bridge.set_tab_overflow_mode("wrap");
        pump();
        // 560 px available at 160 px per tab gives three columns.
        check(tab_ui->invoke_tab_hit(20, 60).tab_index == 3
              && tab_ui->invoke_tab_hit(200, 60).tab_index == 4
              && !tab_ui->invoke_tab_hit(20, 85).valid,
              "file drop tab hit loses wrapped rows or visible-row clipping");
        std::cout << "Headless selection, drag and inline rename passed\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
