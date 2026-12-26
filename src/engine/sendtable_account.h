//=============================================================================//
//
// Purpose: Measure a received SendTable set the way the class-info build will
// flatten it, before it runs.
//
// The build fills fixed accumulators per class root: 2047 props per array and 512
// exclude triples, with no bound of its own. It walks every non-excluded datatable,
// collapsible or not, into the same arrays, and skips any prop an exclude names, so
// an excluded datatable takes its whole subtree out of the total.
//
//=============================================================================//
#ifndef ENGINE_SENDTABLE_ACCOUNT_H
#define ENGINE_SENDTABLE_ACCOUNT_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Prop flags as they arrive on the wire.
constexpr uint32_t SENDTABLE_PROP_EXCLUDE      = 0x40;
constexpr uint32_t SENDTABLE_PROP_INSIDE_ARRAY = 0x80;
constexpr uint32_t SENDTABLE_PROP_DATATABLE    = 10; // prop type

struct SendTableDatatableProp_t
{
	std::string prop;
	std::string table;
	bool bFlattened; // inside-array datatables only feed the exclude collection
};

struct SendTableExclude_t
{
	std::string table;
	std::string prop;
};

struct SendTableBody_t
{
	std::vector<std::string> leaves;
	std::vector<SendTableDatatableProp_t> datatables;
	std::vector<SendTableExclude_t> excludes;

	// nType, nFlags and the two names exactly as the wire carries them; pszTable is
	// the datatable or exclude table string, null for any other prop.
	void AddProp(const uint32_t nType, const uint32_t nFlags, const char* const pszProp, const char* const pszTable)
	{
		if (nFlags & SENDTABLE_PROP_EXCLUDE)
			excludes.push_back({ pszTable ? pszTable : "", pszProp });
		else if (nType == SENDTABLE_PROP_DATATABLE)
			datatables.push_back({ pszProp, pszTable ? pszTable : "", (nFlags & SENDTABLE_PROP_INSIDE_ARRAY) == 0 });
		else if ((nFlags & SENDTABLE_PROP_INSIDE_ARRAY) == 0)
			leaves.emplace_back(pszProp);
	}
};

class CSendTableAccount
{
public:
	enum Result_t
	{
		RESULT_OK = 0,
		RESULT_OVER,
		RESULT_CYCLE,
		RESULT_DEPTH,
		RESULT_WORK,
		RESULT_SET_TOO_LARGE,
	};

	struct Report_t
	{
		std::string table;
		int nLeaf = 0;
		int nDatatable = 0;
		int nExclude = 0;
	};

	static const char* ResultName(const Result_t eResult)
	{
		static const char* const s_names[] = { "ok", "overrun", "cycle", "nesting", "work", "set too large" };
		return s_names[eResult];
	}

	void Reset(void)
	{
		m_nodes.clear();
		m_byName.clear();
		m_nEdges = 0;
		m_nLeafNames = 0;
		m_bTooLarge = false;
	}

	// A repeated table name binds to whichever body the native resolves, so the
	// account holds the union: never below either body, never counted twice.
	void Record(const char* const pszTable, SendTableBody_t&& body)
	{
		if (m_bTooLarge)
			return;

		int iNode;
		const auto it = m_byName.find(pszTable);
		if (it != m_byName.end())
		{
			iNode = it->second;
		}
		else
		{
			if (static_cast<int>(m_nodes.size()) >= MAX_TABLES)
			{
				m_bTooLarge = true;
				return;
			}
			iNode = static_cast<int>(m_nodes.size());
			m_nodes.emplace_back();
			m_nodes.back().name = pszTable;
			m_byName.emplace(m_nodes.back().name, iNode);
		}

		// The native counts every prop, so a name repeated inside one body counts each
		// time; only the same occurrence in a repeated body is the same prop.
		Node_t& node = m_nodes[iNode];
		std::unordered_map<std::string, int> occurrences;
		for (const std::string& leaf : body.leaves)
		{
			++occurrences[leaf];
			if (++m_nLeafNames > MAX_LEAF_NAMES)
			{
				m_bTooLarge = true;
				return;
			}
		}
		for (const auto& leaf : occurrences)
		{
			int& nKnown = node.leafCounts[leaf.first];
			if (leaf.second > nKnown)
			{
				node.nLeaves += leaf.second - nKnown;
				nKnown = leaf.second;
			}
		}

		occurrences.clear();
		for (SendTableDatatableProp_t& dt : body.datatables)
		{
			const std::string key = dt.prop + '\n' + dt.table;
			if (node.seenDatatables.insert(key + '\n' + std::to_string(occurrences[key]++)).second)
			{
				if (++m_nEdges > MAX_EDGES)
				{
					m_bTooLarge = true;
					return;
				}
				node.datatables.push_back(std::move(dt));
			}
		}

		occurrences.clear();
		for (SendTableExclude_t& exclude : body.excludes)
		{
			const std::string key = exclude.table + '\n' + exclude.prop;
			if (node.seenExcludes.insert(key + '\n' + std::to_string(occurrences[key]++)).second)
			{
				if (++m_nEdges > MAX_EDGES)
				{
					m_bTooLarge = true;
					return;
				}
				node.excludes.push_back(std::move(exclude));
			}
		}
	}

	// Any received table can be a class root, so each is measured as one.
	Result_t Measure(Report_t& report) const
	{
		report = Report_t();
		if (m_bTooLarge)
			return RESULT_SET_TOO_LARGE;

		std::vector<uint8_t> inPath(m_nodes.size(), 0);
		uint32_t nWork = 0;
		for (int i = 0; i < static_cast<int>(m_nodes.size()); ++i)
		{
			ExcludeMap_t excluded;
			int nExclude = 0;
			Result_t eResult = CollectExcludes(i, 0, inPath, excluded, nExclude, nWork);
			int nLeaf = 0;
			int nDatatable = 0;
			if (eResult == RESULT_OK)
				eResult = Flatten(i, 0, inPath, excluded, nLeaf, nDatatable, nWork);
			if (eResult == RESULT_OK)
				continue;

			report.table = m_nodes[i].name;
			report.nLeaf = nLeaf;
			report.nDatatable = nDatatable;
			report.nExclude = nExclude;
			return eResult;
		}
		return RESULT_OK;
	}

private:
	static constexpr int      MAX_TABLES     = 4096;
	static constexpr int      MAX_EDGES      = 65536;
	static constexpr int      MAX_LEAF_NAMES = 1 << 20;
	static constexpr int      MAX_FLAT       = 2047;
	static constexpr int      MAX_EXCLUDES   = 512;
	static constexpr int      MAX_DEPTH      = 64;
	static constexpr uint32_t MAX_WORK       = 4u << 20;

	struct Node_t
	{
		std::string name;
		std::unordered_map<std::string, int> leafCounts;
		int nLeaves = 0;
		std::vector<SendTableDatatableProp_t> datatables;
		std::vector<SendTableExclude_t> excludes;
		std::unordered_set<std::string> seenDatatables;
		std::unordered_set<std::string> seenExcludes;
	};

	typedef std::unordered_map<int, std::unordered_set<std::string>> ExcludeMap_t;

	int FindNode(const std::string& name) const
	{
		const auto it = m_byName.find(name);
		return it == m_byName.end() ? -1 : it->second;
	}

	Result_t CollectExcludes(const int iNode, const int nDepth, std::vector<uint8_t>& inPath,
		ExcludeMap_t& excluded, int& nExclude, uint32_t& nWork) const
	{
		if (inPath[iNode])
			return RESULT_CYCLE;
		if (nDepth > MAX_DEPTH)
			return RESULT_DEPTH;
		if (++nWork > MAX_WORK)
			return RESULT_WORK;

		const Node_t& node = m_nodes[iNode];
		for (const SendTableExclude_t& exclude : node.excludes)
		{
			if (++nExclude > MAX_EXCLUDES)
				return RESULT_OVER;
			const int iTarget = FindNode(exclude.table);
			if (iTarget >= 0)
				excluded[iTarget].insert(exclude.prop);
		}

		inPath[iNode] = 1;
		Result_t eResult = RESULT_OK;
		for (const SendTableDatatableProp_t& dt : node.datatables)
		{
			const int iChild = FindNode(dt.table);
			if (iChild < 0)
				continue;
			eResult = CollectExcludes(iChild, nDepth + 1, inPath, excluded, nExclude, nWork);
			if (eResult != RESULT_OK)
				break;
		}
		inPath[iNode] = 0;
		return eResult;
	}

	Result_t Flatten(const int iNode, const int nDepth, std::vector<uint8_t>& inPath,
		const ExcludeMap_t& excluded, int& nLeaf, int& nDatatable, uint32_t& nWork) const
	{
		if (inPath[iNode])
			return RESULT_CYCLE;
		if (nDepth > MAX_DEPTH)
			return RESULT_DEPTH;
		if (++nWork > MAX_WORK)
			return RESULT_WORK;

		const Node_t& node = m_nodes[iNode];
		const auto itExcluded = excluded.find(iNode);
		const std::unordered_set<std::string>* const pExcluded =
			itExcluded == excluded.end() ? nullptr : &itExcluded->second;

		nLeaf += node.nLeaves;
		if (pExcluded)
		{
			for (const std::string& prop : *pExcluded)
			{
				const auto itLeaf = node.leafCounts.find(prop);
				if (itLeaf != node.leafCounts.end())
					nLeaf -= itLeaf->second;
			}
		}
		if (nLeaf > MAX_FLAT)
			return RESULT_OVER;

		inPath[iNode] = 1;
		Result_t eResult = RESULT_OK;
		for (const SendTableDatatableProp_t& dt : node.datatables)
		{
			if (!dt.bFlattened || (pExcluded && pExcluded->count(dt.prop)))
				continue;

			if (++nDatatable > MAX_FLAT)
			{
				eResult = RESULT_OVER;
				break;
			}

			// An unbound child is not flattened by the native either.
			const int iChild = FindNode(dt.table);
			if (iChild < 0)
				continue;
			eResult = Flatten(iChild, nDepth + 1, inPath, excluded, nLeaf, nDatatable, nWork);
			if (eResult != RESULT_OK)
				break;
		}
		inPath[iNode] = 0;
		return eResult;
	}

	std::vector<Node_t> m_nodes;
	std::unordered_map<std::string, int> m_byName;
	int m_nEdges = 0;
	int m_nLeafNames = 0;
	bool m_bTooLarge = false;
};

#endif // ENGINE_SENDTABLE_ACCOUNT_H
