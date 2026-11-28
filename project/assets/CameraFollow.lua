public("target", object)
public("smoothing", 8)

function update(self, dt)
    local t = self.target
    if not t then return end
    local k = 1 - math.exp(-self.smoothing * dt)
    self.x = self.x + (t.x - self.x) * k
    self.y = self.y + (t.y - self.y) * k
end