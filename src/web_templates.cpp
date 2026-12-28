#include <flat_map>
#include <functional>
#include <string>

// Explicit instantiation for ParamMap::data so app TUs do not re-instantiate std::flat_map.
template class std::flat_map<std::string, std::string, std::less<>>;
