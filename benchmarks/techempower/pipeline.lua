-- TechEmpower Framework Benchmarks HTTP/1.1 pipelining script for wrk
-- Sends a batch of 16 pipelined GET requests per socket write.
init = function(args)
  local depth = tonumber(args[1]) or 16
  local r = {}
  for i = 1, depth do
    r[i] = wrk.format(nil, nil)
  end
  req = table.concat(r)
end

request = function()
  return req
end
