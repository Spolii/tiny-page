public("health", 3)

function hurt(self, amount)
    self.health = self.health - amount
    log("health is now " .. self.health)
end