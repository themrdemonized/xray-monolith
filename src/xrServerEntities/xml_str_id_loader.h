#pragma once

#ifdef XRGAME_EXPORTS
#include "ui/xrUIXmlParser.h"
#else // XRGAME_EXPORTS
#include "xrUIXmlParser.h"
#include "object_broker.h"
#endif // XRGAME_EXPORTS

//T_ID    - уникальный текстовый идентификатор (аттрибут id в XML файле)
//T_INDEX - уникальный числовой индекс
//T_INIT -  класс где определена статическая InitXmlIdToIndex
//          функция инициализации file_str и tag_name

//структура хранит строковый id элемента
//файл и позицию, где этот элемент находится
struct ITEM_DATA
{
    shared_str id;
    int index;
    int pos_in_file;
    CUIXml* _xml;
    //item node in _xml, same as NavigateToNode(tag_name, pos_in_file) from the root
    XML_NODE* _node;
    //loaded shared data of the item, NULL until the owner class caches it
    mutable void* _shared_data = NULL;
};

typedef xr_vector<ITEM_DATA> T_VECTOR;
typedef xr_unordered_map<shared_str, int> T_ID_MAP;

void _destroy_item_data_vector_cont(T_VECTOR* vec);

#define TEMPLATE_SPECIALIZATION template <typename T_INIT>
#define CSXML_IdToIndex CXML_IdToIndex<T_INIT>

TEMPLATE_SPECIALIZATION
class CXML_IdToIndex
{
public:
private:
    static T_VECTOR* m_pItemDataVector;
    //id -> position in m_pItemDataVector, built together with it in InitInternal
    static T_ID_MAP* m_pItemIdMap;

protected:
    //имена xml файлов (разделенных запятой) из которых
    //производить загрузку элементов
    static LPCSTR file_str;
    //имена тегов
    static LPCSTR tag_name;

public:
    CXML_IdToIndex();
    virtual ~CXML_IdToIndex();

    static void InitInternal();

    static const ITEM_DATA* GetById(const shared_str& str_id, bool no_assert = false);
    static const ITEM_DATA* GetByIndex(int index, bool no_assert = false);

    static const int IdToIndex(const shared_str& str_id, int default_index = T_INDEX(-1), bool no_assert = false)
    {
        const ITEM_DATA* item = GetById(str_id, no_assert);
        return item ? item->index : default_index;
    }

    static const shared_str IndexToId(int index, shared_str default_id = NULL, bool no_assert = false)
    {
        const ITEM_DATA* item = GetByIndex(index, no_assert);
        return item ? item->id : default_id;
    }

    static const int GetMaxIndex()
    {
        return m_pItemDataVector->size() - 1;
    }

    //удаление статичекого массива
    static void DeleteIdToIndexData();
};

TEMPLATE_SPECIALIZATION
typename T_VECTOR* CSXML_IdToIndex::m_pItemDataVector = NULL;
TEMPLATE_SPECIALIZATION
typename T_ID_MAP* CSXML_IdToIndex::m_pItemIdMap = NULL;

TEMPLATE_SPECIALIZATION
LPCSTR CSXML_IdToIndex::file_str = NULL;
TEMPLATE_SPECIALIZATION
LPCSTR CSXML_IdToIndex::tag_name = NULL;

TEMPLATE_SPECIALIZATION
CSXML_IdToIndex::CXML_IdToIndex()
{
}

TEMPLATE_SPECIALIZATION
CSXML_IdToIndex::~CXML_IdToIndex()
{
}

TEMPLATE_SPECIALIZATION
const typename ITEM_DATA* CSXML_IdToIndex::GetById(const shared_str& str_id, bool no_assert)
{
    T_INIT::InitXmlIdToIndex();
    T_ID_MAP::const_iterator it = m_pItemIdMap->find(str_id);

    if (m_pItemIdMap->end() == it)
    {
        int i = 0;
        Msg("item with id [%s] not found in files:", str_id.c_str());
        for (T_VECTOR::iterator it = m_pItemDataVector->begin(); m_pItemDataVector->end() != it; ++it, i++)
            Msg("[%d]=[%s]", i, *(*it).id);

        R_ASSERT3(no_assert, "item not found, id", str_id.c_str());
        return NULL;
    }

    return &(*m_pItemDataVector)[it->second];
}

TEMPLATE_SPECIALIZATION
const typename ITEM_DATA* CSXML_IdToIndex::GetByIndex(int index, bool no_assert)
{
    if ((size_t)index >= m_pItemDataVector->size())
    {
        R_ASSERT3(no_assert, "item by index not found in files", file_str);
        return NULL;
    }
    return &(*m_pItemDataVector)[index];
}

TEMPLATE_SPECIALIZATION
void CSXML_IdToIndex::DeleteIdToIndexData()
{
    VERIFY(m_pItemDataVector);
    _destroy_item_data_vector_cont(m_pItemDataVector);

    xr_delete(m_pItemDataVector);
    xr_delete(m_pItemIdMap);
}

TEMPLATE_SPECIALIZATION
typename void CSXML_IdToIndex::InitInternal()
{
    VERIFY(!m_pItemDataVector);
    T_INIT::InitXmlIdToIndex();

    m_pItemDataVector = xr_new<T_VECTOR>();
    m_pItemIdMap = xr_new<T_ID_MAP>();

    VERIFY(file_str);
    VERIFY(tag_name);

    string_path xml_file;
    int count = _GetItemCount(file_str);
    int index = 0;
    for (int it = 0; it < count; ++it)
    {
        _GetItem(file_str, it, xml_file);

        CUIXml* uiXml = xr_new<CUIXml>();
        xr_string xml_file_full;
        xml_file_full = xml_file;
        xml_file_full += ".xml";
        uiXml->Load(CONFIG_PATH, "gameplay", xml_file_full.c_str());

        //общий список
        int items_num = uiXml->GetNodesNum(uiXml->GetRoot(), tag_name);

        //walk the item nodes once instead of searching node i from the first child every time
        XML_NODE* item_node = NULL;
        for (int i = 0; i < items_num; ++i)
        {
            item_node = i ? item_node->NextSibling(tag_name) : uiXml->GetRoot()->FirstChild(tag_name);
            LPCSTR item_name = uiXml->ReadAttrib(item_node, "id", NULL);

            string256 buf;
            xr_sprintf(buf, "id for item don't set, number %d in %s", i, xml_file);
            R_ASSERT2(item_name, buf);

            //проверетить ID на уникальность
            shared_str item_id = item_name;
            R_ASSERT3(m_pItemIdMap->end() == m_pItemIdMap->find(item_id), "duplicate item id", item_name);

            m_pItemIdMap->emplace(item_id, (int)m_pItemDataVector->size());

            ITEM_DATA data;
            data.id = item_id;
            data.index = index;
            data.pos_in_file = i;
            //.				data.file_name		= xml_file;
            data._xml = uiXml;
            data._node = item_node;
            m_pItemDataVector->push_back(data);

            index++;
        }
        if (0 == items_num)
            delete_data(uiXml);
    }
}

#undef TEMPLATE_SPECIALIZATION
