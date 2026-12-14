-- @revet:name: by_owner
-- @revet:model: User
-- @revet:param: owner string
-- @revet:param: lim int
SELECT id, name, email, role FROM items WHERE owner = :owner OR alt = :owner ORDER BY id LIMIT :lim;

-- @revet:name: everyone
-- @revet:model: User
SELECT id, name, email, role FROM items ORDER BY id;
