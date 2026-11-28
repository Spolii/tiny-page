public("player", object)

function start(self)
    if self.player then self.player:hurt(1) end
end