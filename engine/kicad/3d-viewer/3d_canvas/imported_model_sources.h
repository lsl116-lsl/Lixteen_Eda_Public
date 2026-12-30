// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <map>
#include <memory>

class BOARD;
class FOOTPRINT;

// Scene-local compatibility data. A library body never becomes a board edit,
// a BOM change, or an implicit library update when a legacy project is saved.
class IMPORTED_MODEL_SOURCES
{
public:
    void Reload( const BOARD* aBoard );
    const FOOTPRINT* Source( const FOOTPRINT* aPlaced ) const;
    int InferredMount( const FOOTPRINT* aPlaced ) const;

private:
    std::map<const FOOTPRINT*, std::shared_ptr<FOOTPRINT>> m_bodies;
    std::map<const FOOTPRINT*, int> m_mounts;
};
