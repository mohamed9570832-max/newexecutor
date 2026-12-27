-- RobRush example script — demonstrates the available UNC surface.
-- Execute it from the EXE Editor/Scripts tab (Ctrl+Enter) or the in-game
-- overlay editor. Everything here is game-independent.

print("[example] hello from RobRush!")
warn("[example] warnings look like this")

-- Identity / environment checks --------------------------------------------
print("[example] identity:", getidentity and getidentity() or "n/a")

-- Filesystem (sandboxed to %APPDATA%\RobRush\workspace) ----------------------
writefile("example/hello.txt", "written by RobRush example\n")
if readfile("example/hello.txt") then
    print("[example] readfile round-trip OK:", readfile("example/hello.txt"))
end
for _, name in ipairs(listfiles("example") or {}) do
    print("[example] workspace file:", name)
end

-- HTTP (WinHTTP-backed; respects config http_timeout_ms) --------------------
local ok, res = pcall(function()
    return http_request({
        Url = "https://httpbin.org/get",
        Method = "GET",
    })
end)
if ok and res then
    print("[example] http status:", res.StatusCode or res.statusCode or "?")
else
    warn("[example] http_request unavailable or failed (offline?)")
end

-- Lua language ---------------------------------------------------------------
local t = {}
for i = 1, 3 do t[i] = i * i end
print("[example] squares:", table.concat(t, ", "))

print("[example] done — check the Console tab of the EXE or the overlay console")
