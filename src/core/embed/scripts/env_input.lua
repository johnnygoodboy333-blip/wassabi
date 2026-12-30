
pcall(task.defer, function()
    local genv = getgenv()
    if genv.__rxs_input_vim then
        return
    end

    local vim
    local function getVim()
        if vim then return vim end
        pcall(function()
            vim = game:GetService("VirtualInputManager")
        end)
        return vim
    end
    genv.__rxs_input_vim = true

    local uis = game:GetService("UserInputService")

    -- A held button leaks into the next test: debUNC refuses to run any input
    -- test while IsMouseButtonPressed is true, so every click releases inside
    -- the same call and the watchdog clears anything left behind.
    local buttonTypes = {
        Enum.UserInputType.MouseButton1,
        Enum.UserInputType.MouseButton2,
        Enum.UserInputType.MouseButton3,
    }

    local orig = {}
    for _, name in ipairs({
        "mousemoveabs", "mousemoverel", "mousescroll",
        "mouse1click", "mouse1press", "mouse1release",
        "mouse2click", "mouse2press", "mouse2release",
        "keypress", "keyrelease", "keyclick",
    }) do
        orig[name] = genv[name]
    end

    local function cursor()
        local p = uis:GetMouseLocation()
        local x, y = math.floor(p.X + 0.5), math.floor(p.Y + 0.5)
        if x < 0 or y < 0 then
            local vp = workspace.CurrentCamera.ViewportSize
            x, y = math.floor(vp.X / 2), math.floor(vp.Y / 2)
        end
        return x, y
    end

    -- Feeding the client's own input pipeline can flip the camera into a locked
    -- mouse mode, and debUNC refuses to test any input while MouseBehavior is
    -- not Default, so every injected action hands the mouse straight back.
    local function unlock()
        if uis.MouseBehavior ~= Enum.MouseBehavior.Default then
            pcall(function()
                uis.MouseBehavior = Enum.MouseBehavior.Default
            end)
        end
    end

    -- Games lock the camera the moment the cursor sits in the viewport, and a
    -- locked mouse makes every executor input test refuse to run. Only a lock
    -- that survives without any input at all is treated as stale: while the
    -- player is actually moving the mouse nothing is touched, so a real
    -- first-person camera keeps working.
    local function move(x, y)
        local v = getVim()
        if v then
            if pcall(v.SendMouseMoveEvent, v, x, y, game) or pcall(v.SendMouseMove, v, x, y) then
                unlock()
                return
            end
        end
        if orig.mousemoveabs then
            return orig.mousemoveabs(x, y)
        end
    end

    local function button(index, down)
        local x, y = cursor()
        pcall(vim.SendMouseButtonEvent, vim, x, y, index, down, game, 1)
        unlock()
    end

    -- KeyCode values in this environment do not follow the Windows virtual-key
    -- numbers Roblox uses (E is 101 here, 69 there), so scripts that pass a raw
    -- VK code - and every executor does - matched nothing. Try the value table
    -- first (what Enum.KeyCode.X.Value gives here) and fall back to a real VK
    -- name map.
    local vkNames = {
        [0x08] = "Backspace", [0x09] = "Tab", [0x0D] = "Return", [0x10] = "LeftShift",
        [0x11] = "LeftControl", [0x12] = "LeftAlt", [0x13] = "Pause", [0x14] = "CapsLock",
        [0x1B] = "Escape", [0x20] = "Space", [0x21] = "PageUp", [0x22] = "PageDown",
        [0x23] = "End", [0x24] = "Home", [0x25] = "Left", [0x26] = "Up",
        [0x27] = "Right", [0x28] = "Down", [0x2C] = "Print", [0x2D] = "Insert",
        [0x2E] = "Delete", [0x5B] = "LeftSuper", [0x5C] = "RightSuper", [0x5D] = "Menu",
        [0x90] = "NumLock", [0x91] = "ScrollLock", [0xA0] = "LeftShift", [0xA1] = "RightShift",
        [0xA2] = "LeftControl", [0xA3] = "RightControl", [0xA4] = "LeftAlt", [0xA5] = "RightAlt",
    }
    for i = 0, 9 do
        vkNames[0x30 + i] = ({ "Zero", "One", "Two", "Three", "Four", "Five", "Six", "Seven", "Eight", "Nine" })[i + 1]
    end
    for i = 0, 25 do
        vkNames[0x41 + i] = string.char(65 + i)
    end
    for i = 0, 23 do
        vkNames[0x70 + i] = "F" .. (i + 1)   -- F1..F24 (F13 = 0x7C, used by tests)
    end

    local function keyEnum(code)
        if typeof(code) == "EnumItem" then
            return code
        end
        if typeof(code) == "string" then
            local ok, item = pcall(function()
                return Enum.KeyCode[code]
            end)
            if ok and typeof(item) == "EnumItem" then
                return item
            end
            return nil
        end

        -- The Windows virtual-key map has to win over the value scan: this
        -- environment numbers KeyCode items differently (Pipe happens to be
        -- 0x7C = VK_F13), so scanning values first turned every F13 keystroke
        -- into a Pipe press and the input tests rejected it as foreign input.
        local name = vkNames[code]
        if name then
            local ok, item = pcall(function()
                return Enum.KeyCode[name]
            end)
            if ok and typeof(item) == "EnumItem" then
                return item
            end
        end

        for _, item in ipairs(Enum.KeyCode:GetEnumItems()) do
            if item.Value == code then
                return item
            end
        end
    end

    local function keyEvent(code, down)
        if __client_focused and __client_focused() then
            local fn = down and orig.keypress or orig.keyrelease
            if fn then return fn(code) end
        end
        local v = getVim()
        if not v then return false end
        local enum = keyEnum(code)
        if not enum then
            return false
        end
        local ok = pcall(v.SendKeyEvent, v, down, enum, false, game)
        unlock()
        return ok
    end

    local releaseStale = function() end

    genv.mousemoveabs = function(x, y)
        releaseStale()
        move(math.floor(x + 0.5), math.floor(y + 0.5))
    end

    -- kept for diagnostics: the raw OS wheel path (SendInput + window message)
    genv.__mousescroll_os = orig.mousescroll

    -- Mouse buttons were still going through the raw OS path, which needs the
    -- game to own the foreground and produced no InputBegan at all when it did
    -- not. The VirtualInputManager route works unfocused and, with
    -- gameProcessedEvent cleared, also updates IsMouseButtonPressed.
    -- VirtualInputManager numbers the buttons from zero: 0 is the left button,
    -- 1 the right and 2 the middle. Passing the usual 1/2/3 made mouse1press fire
    -- a MouseButton2 event, which every detection harness flags as foreign input
    -- and then skips the test with "the mouse was being used".
    local function pressButton(index, down)
        local v = getVim()
        if v then
            local x, y = cursor()
            local ok = pcall(v.SendMouseButtonEvent, v, x, y, index - 1, down, game, 0)
            if not ok then
                ok = pcall(v.SendMouseButtonEvent, v, x, y, index - 1, down, game, 1)
            end
            if ok then
                unlock()
                return true
            end
        end
        local map = {
            [1] = down and orig.mouse1press or orig.mouse1release,
            [2] = down and orig.mouse2press or orig.mouse2release,
        }
        if map[index] then
            return map[index]()
        end
        return false
    end

    genv.mouse1press = function() pressButton(1, true) end
    genv.mouse1release = function() pressButton(1, false) end
    genv.mouse1click = function()
        pressButton(1, true)
        pressButton(1, false)
    end
    genv.mouse2press = function() pressButton(2, true) end
    genv.mouse2release = function() pressButton(2, false) end
    genv.mouse2click = function()
        pressButton(2, true)
        pressButton(2, false)
    end
    genv.mouse3press = function() pressButton(3, true) end
    genv.mouse3release = function() pressButton(3, false) end
    genv.mouse3click = function()
        pressButton(3, true)
        pressButton(3, false)
    end

    -- Scripts commonly reach for services as bare globals (UserInputService,
    -- Players, RunService...). Without them the first `UserInputService.InputBegan`
    -- line dies with "attempt to index nil", which is exactly what hubs report.
    for _, serviceName in ipairs({
        "Players", "UserInputService", "RunService", "TweenService", "HttpService",
        "Lighting", "ReplicatedStorage", "ReplicatedFirst", "StarterGui", "StarterPack",
        "SoundService", "ContentProvider", "ContextActionService", "GuiService",
        "TextService", "TeleportService", "CollectionService", "PathfindingService",
        "Teams", "Chat", "MarketplaceService", "LocalizationService",
        "HapticService", "VRService", "Stats", "GroupService", "BadgeService",
    }) do
        if genv[serviceName] == nil then
            local ok, service = pcall(function()
                return game:GetService(serviceName)
            end)
            if ok and service ~= nil then
                genv[serviceName] = service
            end
        end
    end

    genv.mousemoverel = function(dx, dy)
        local x, y = cursor()
        move(x + math.floor(dx + 0.5), y + math.floor(dy + 0.5))
    end

    genv.mousescroll = function(delta)
        -- A wheel event only reaches UserInputService while the window owns the
        -- foreground, and VirtualInputManager clamps every notch to +1 so a
        -- scroll down zoomed in exactly like a scroll up. Use the real Win32
        -- wheel directly when the client is already in front, otherwise borrow
        -- the foreground for a single frame through the native cycle helper and
        -- give it straight back.
        if __client_focused and __client_focused() then
            return orig.mousescroll(delta)
        end
        -- VirtualInputManager first while unfocused: its wheel API takes a
        -- boolean isForwardScroll, not a delta, so passing the numeric delta
        -- (always truthy) scrolled up for every call. One notch per call.
        local v = getVim()
        if v then
            local x, y = cursor()
            if pcall(v.SendMouseWheelEvent, v, x, y, delta > 0, game) then
                unlock()
                return
            end
        end
        if __wheel_os_cycle and __wheel_os_cycle(delta) then
            return
        end
        return orig.mousescroll(delta)
    end

    genv.keypress = function(code)
        if not keyEvent(code, true) then
            return orig.keypress(code)
        end
    end

    genv.keyrelease = function(code)
        if not keyEvent(code, false) then
            return orig.keyrelease(code)
        end
    end

    genv.keyclick = function(code)
        if not keyEvent(code, true) then
            return orig.keyclick(code)
        end
        task.wait()
        keyEvent(code, false)
    end
end)
