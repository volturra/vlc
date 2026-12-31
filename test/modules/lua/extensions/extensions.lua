function descriptor()
  return {
    title = "test",
    version = "0.0.1",
    author = "VideoLAN",
    shortdesc = "Test example",
    description = "Test description",
    capabilities = {
        "menu",
        "input-listener",
        "meta-listener",
        "playing-listener",
     }
  }
end

function signal_test(event_name)
  vlc.msg.dbg("lua test event: " .. event_name)
  libvlc = vlc.object.libvlc()
  vlc.var.trigger_callback(libvlc, "test-lua-" .. event_name)
end

function activate()
  signal_test("activate")
end

function close()
  signal_test("close")
end

function deactivate()
  signal_test("deactivate")
end

function input_changed()
  signal_test("input-changed")
end

function playing_changed()
  signal_test("playing-changed")
end

function meta_changed()
  signal_test("meta-changed")
end

local dialog, button

-- The test queues other clicks while the "click" event is triggered
local function click_delete()
  signal_test("click")
  dialog:del_widget(button)
  button = nil
end

local function click_replace()
  signal_test("click")
  dialog = nil
  collectgarbage()
  trigger_menu(1)
end

local function click_deleted()
  signal_test("click-deleted")
end

function trigger_menu(id)
  dialog = vlc.dialog("test")
  dialog:add_button("delete", click_delete)
  dialog:add_button("replace", click_replace)
  button = dialog:add_button("deleted", click_deleted)
  dialog:show()
end

-- Runs in the thread that asks for the menu
function menu()
  signal_test("menu")
  dialog = nil
  button = nil
  collectgarbage()
  return { "Show the dialog" }
end

-- There is no vlc table when the script is scanned
if vlc and vlc.var.get(vlc.object.libvlc(), "test-lua-block") then
  signal_test("load")
  vlc.net.poll({})
end
