-- Record the centre label on a fixed viewport.
local hud
local function ignore(...) end
local ui = {
    on_hud = function(draw) hud = draw end,
    draw_rect = ignore,
    draw_rect_gradient = ignore,
    draw_rect_outline = ignore,
    draw_line = ignore,
    viewport_size = function() return 1920, 1080 end,
    draw_text_px = function(x, _, label)
        if math.abs(x - 960) < 0.1 then
            vise.log("compass centre " .. label)
        end
        return true
    end,
}
local now = 0
local real = vise
local vise = setmetatable({
    ui = ui,
    time = setmetatable({ clock = function() return now end }, { __index = real.time }),
    native = setmetatable({
        call = function(name, ...)
            if name == "MISC::GET_FRAME_COUNT" then return now * 60 end
            return real.native.call(name, ...)
        end,
    }, { __index = real.native }),
    on_tick = function(update)
        real.on_tick(function(dt)
            now += 1 / 60
            update(dt)
            hud()
        end)
    end,
}, { __index = real })
