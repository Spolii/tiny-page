public("speed", 90)

function fixed_update(self, dt)
    local dx, dy = 0, 0
    if key_down("Left")  then dx = dx - 1 end
    if key_down("Right") then dx = dx + 1 end
    if key_down("Up")    then dy = dy - 1 end
    if key_down("Down")  then dy = dy + 1 end
    self.x = self.x + dx * self.speed * dt
    self.y = self.y + dy * self.speed * dt
end