
// Copyright 2026 The Lynx Authors. All rights reserved.
// Licensed under the Apache License Version 2.0 that can be found in the
// LICENSE file in the root directory of this source tree.

#define private public
#define protected public

#include "core/list/decoupled_list_layout_manager.h"

#include "core/list/decoupled_list_container_impl.h"
#include "core/value_wrapper/value_impl_lepus.h"
#include "testing/fiber_data_source.h"
#include "testing/mock_list_element.h"
#include "testing/mock_list_item_element.h"
#include "testing/radon_data_source.h"
#include "testing/utils.h"
#include "third_party/googletest/googletest/include/gtest/gtest.h"

namespace lynx {
namespace list {

using ::testing::_;
using ::testing::Return;

class ListLayoutManagerTest : public ::testing::Test {
 public:
  ListLayoutManagerTest() = default;
  ~ListLayoutManagerTest() override = default;

  std::unique_ptr<MockListElement> mock_list_element_{nullptr};
  std::unique_ptr<ListContainerImpl> list_container_impl_{nullptr};
  std::shared_ptr<pub::PubValueFactoryDefault> value_factory_{nullptr};
  ListAdapter* list_adapter_{nullptr};
  ListLayoutManager* list_layout_manager_{nullptr};

  void SetUp() override {
    value_factory_ = std::make_shared<pub::PubValueFactoryDefault>();
    mock_list_element_ = std::make_unique<MockListElement>();
    list_container_impl_ = std::make_unique<ListContainerImpl>(
        mock_list_element_.get(), value_factory_);
    list_adapter_ = list_container_impl_->list_adapter();
    list_layout_manager_ = list_container_impl_->list_layout_manager();
  }

  void InitFiberDataSource() {
    testing::InsertAction insert_action{
        .insert_ops_ = {
            {.position_ = 0, "A_0", 100, false, false, false, false},
            {.position_ = 1, "B_1", 100, false, false, false, false},
            {.position_ = 2, "C_2", 100, false, false, false, false},
            {.position_ = 3, "D_3", 100, false, false, false, false},
            {.position_ = 4, "E_4", 100, false, false, false, false},
            {.position_ = 5, "F_5", 100, false, false, false, false},
            {.position_ = 6, "G_6", 100, false, false, false, false},
            {.position_ = 7, "H_7", 100, false, false, false, false},
            {.position_ = 8, "I_8", 100, false, false, false, false},
            {.position_ = 9, "J_9", 100, false, false, false, false},
        }};
    testing::FiberDataSource fiber_data_source{
        .insert_action_ = insert_action,
    };
    LIST_CONTAINER_DEFINE_PROP_LEPUS_VALUE(
        FiberUpdateListInfo, lepus::Value(fiber_data_source.Resolve()));
    list_container_impl_->ResolveAttribute(*key, value);
    list_container_impl_->PropsUpdateFinish();
  }

  void InitLayoutAttrs(std::string list_type, int span_count,
                       std::string scroll_orientation, float main_axis_gap,
                       float cross_axis_gap, float list_main_size,
                       float list_cross_size) {
    {
      LIST_CONTAINER_DEFINE_PROP_VALUE(ListType, String, list_type);
      list_container_impl_->ResolveAttribute(*key, *value);
      list_layout_manager_ = list_container_impl_->list_layout_manager();
    }
    {
      LIST_CONTAINER_DEFINE_PROP_VALUE(SpanCount, Number, span_count);
      list_container_impl_->ResolveAttribute(*key, *value);
    }
    {
      LIST_CONTAINER_DEFINE_PROP_VALUE(ScrollOrientation, String,
                                       scroll_orientation);
      list_container_impl_->ResolveAttribute(*key, *value);
    }
    list_container_impl_->ResolveListAxisGap(
        tasm::CSSPropertyID::kPropertyIDListMainAxisGap, main_axis_gap);
    list_container_impl_->ResolveListAxisGap(
        tasm::CSSPropertyID::kPropertyIDListCrossAxisGap, cross_axis_gap);
    if (scroll_orientation == kPropValueScrollOrientationVertical) {
      mock_list_element_->height_ = list_main_size;
      mock_list_element_->width_ = list_cross_size;
    } else {
      mock_list_element_->height_ = list_cross_size;
      mock_list_element_->width_ = list_main_size;
    }
    list_container_impl_->PropsUpdateFinish();
  }

  ListOrientationHelper* GetOrientationHelper() {
    return list_layout_manager_->list_orientation_helper_.get();
  }
};

TEST_F(ListLayoutManagerTest, InitLayoutAttrs) {
  InitLayoutAttrs("waterfall", 3, "horizontal", 10.f, 5.f, 2000.f, 1000.f);
  EXPECT_TRUE(list_layout_manager_->CanScrollHorizontally());
  EXPECT_EQ(list_layout_manager_->span_count(), 3);
  EXPECT_TRUE(base::FloatsEqual(list_layout_manager_->main_axis_gap(), 10.f));
  EXPECT_TRUE(base::FloatsEqual(list_layout_manager_->cross_axis_gap(), 5.f));
  EXPECT_TRUE(base::FloatsEqual(list_layout_manager_->content_offset(), 0.f));
  EXPECT_TRUE(base::FloatsEqual(list_layout_manager_->content_size(), 0.f));
  EXPECT_TRUE(
      base::FloatsEqual(GetOrientationHelper()->GetMeasurement(), 2000.f));
  EXPECT_TRUE(base::FloatsEqual(GetOrientationHelper()->GetMeasurementInOther(),
                                1000.f));
}

TEST_F(ListLayoutManagerTest,
       SmoothScrollToPositionConvertsHorizontalRTLOffsetAtContainerBoundary) {
  InitFiberDataSource();
  mock_list_element_->is_rtl_ = true;
  mock_list_element_->width_ = 300.f;
  list_layout_manager_->SetOrientation(Orientation::kHorizontal);
  list_layout_manager_->CreateOrUpdateListAnchorManager();
  list_layout_manager_->ResetContentOffsetAndContentSize(0.f, 1000.f);

  ItemHolder* item_holder = list_container_impl_->GetItemHolderForIndex(0);
  ASSERT_NE(item_holder, nullptr);
  item_holder->SetLeft(200.f);

  list_layout_manager_->ScrollToPosition(
      0, 0.f, static_cast<int>(ScrollingInfoAlignment::kTop), true);

  EXPECT_FLOAT_EQ(mock_list_element_->last_scroll_info_offset_, 500.f);
  EXPECT_TRUE(mock_list_element_->last_scroll_info_smooth_);
  EXPECT_FALSE(mock_list_element_->last_scroll_info_scrolling_);
}

TEST_F(ListLayoutManagerTest,
       FlushSmoothScrollInfoConvertsHorizontalRTLOffsetAtContainerBoundary) {
  InitFiberDataSource();
  mock_list_element_->is_rtl_ = true;
  mock_list_element_->width_ = 300.f;
  list_layout_manager_->SetOrientation(Orientation::kHorizontal);
  list_layout_manager_->CreateOrUpdateListAnchorManager();
  list_layout_manager_->ResetContentOffsetAndContentSize(0.f, 1000.f);

  ItemHolder* item_holder = list_container_impl_->GetItemHolderForIndex(0);
  ASSERT_NE(item_holder, nullptr);
  item_holder->SetLeft(200.f);
  list_layout_manager_->list_anchor_manager_->InitScrollToPositionParam(
      item_holder, 0, 0.f, static_cast<int>(ScrollingInfoAlignment::kTop),
      true);

  list_layout_manager_->FlushScrollInfoToPlatformIfNeeded();

  EXPECT_FLOAT_EQ(mock_list_element_->last_scroll_info_offset_, 500.f);
  EXPECT_TRUE(mock_list_element_->last_scroll_info_smooth_);
  EXPECT_TRUE(mock_list_element_->last_scroll_info_scrolling_);
}

TEST_F(ListLayoutManagerTest, IdlePrefetchBindsRetainsAndRecyclesCleanly) {
  InitLayoutAttrs("single", 1, "vertical", 0.f, 0.f, 300.f, 200.f);
  InitFiberDataSource();
  for (int i = 0; i < 10; ++i) {
    list_container_impl_->GetItemHolderForIndex(i)->SetRecyclable(true);
  }

  std::vector<std::unique_ptr<MockListItemElement>> items;
  items.reserve(10);
  for (int i = 0; i < 10; ++i) {
    items.emplace_back(std::make_unique<MockListItemElement>(100 + i));
    items.back()->width_ = 200.f;
    items.back()->height_ = 100.f;
  }
  int bind_count = 0;
  EXPECT_CALL(*mock_list_element_, ComponentAtIndex(_, _, _))
      .WillRepeatedly([&](uint32_t index, int64_t operation_id, bool) {
        ++bind_count;
        auto option = std::make_shared<tasm::PipelineOptions>();
        option->operation_id = operation_id;
        option->has_layout = true;
        list_container_impl_->FinishBindItemHolder(items[index].get(), option);
        return true;
      });
  EXPECT_CALL(*mock_list_element_, EnqueueComponent(_)).WillRepeatedly(Return());

  // Initial layout fills viewport [0, 300) -> indices 0, 1, 2.
  auto options = std::make_shared<tasm::PipelineOptions>();
  list_container_impl_->OnLayoutChildren(options);
  EXPECT_EQ(bind_count, 3);
  EXPECT_FLOAT_EQ(list_layout_manager_->content_offset(), 0.f);
  EXPECT_FALSE(list_adapter_->IsFinishedBinding(
      list_container_impl_->GetItemHolderForIndex(3)));
  EXPECT_FALSE(list_adapter_->IsFinishedBinding(
      list_container_impl_->GetItemHolderForIndex(4)));

  // Idle prefetch forward (+1, 2) binds indices 3 and 4 without shifting offset.
  list_container_impl_->OnIdlePrefetch(1, 2);
  EXPECT_EQ(bind_count, 5);
  EXPECT_FLOAT_EQ(list_layout_manager_->content_offset(), 0.f);
  EXPECT_TRUE(list_adapter_->IsFinishedBinding(
      list_container_impl_->GetItemHolderForIndex(3)));
  EXPECT_TRUE(list_adapter_->IsFinishedBinding(
      list_container_impl_->GetItemHolderForIndex(4)));

  // Small scroll (50px) brings index 3 on-screen with 0 new binds and retains
  // index 4 in the prefetch window (no thrash).
  list_container_impl_->ScrollByPlatformContainer(0.f, 50.f, 0.f, 50.f);
  EXPECT_EQ(bind_count, 5);
  EXPECT_TRUE(list_adapter_->IsFinishedBinding(
      list_container_impl_->GetItemHolderForIndex(3)));
  EXPECT_TRUE(list_adapter_->IsFinishedBinding(
      list_container_impl_->GetItemHolderForIndex(4)));

  // Scrolling far past index 4 recycles stale prefetched holders cleanly.
  list_container_impl_->ScrollByPlatformContainer(0.f, 600.f, 0.f, 600.f);
  EXPECT_TRUE(list_adapter_->IsRecycled(
      list_container_impl_->GetItemHolderForIndex(3)));
  EXPECT_TRUE(list_adapter_->IsRecycled(
      list_container_impl_->GetItemHolderForIndex(4)));

  // Idle prefetch backward (-1, 1) binds index 5 without drifting offset.
  const float offset_before_backward = list_layout_manager_->content_offset();
  list_container_impl_->OnIdlePrefetch(-1, 1);
  EXPECT_FLOAT_EQ(list_layout_manager_->content_offset(),
                  offset_before_backward);
  EXPECT_TRUE(list_adapter_->IsFinishedBinding(
      list_container_impl_->GetItemHolderForIndex(5)));
}

TEST_F(ListLayoutManagerTest,
       MonotonicScrollMatchesFullScanAcrossVariableHeightsAndGap) {
  InitLayoutAttrs("single", 1, "vertical", 8.f, 0.f, 300.f, 200.f);
  testing::InsertAction insert_action;
  const int kCount = 120;
  for (int i = 0; i < kCount; ++i) {
    insert_action.insert_ops_.push_back(testing::InsertOp{
        i, "K_" + std::to_string(i), 50, false, false, false, true});
  }
  testing::FiberDataSource fiber_data_source{.insert_action_ = insert_action};
  LIST_CONTAINER_DEFINE_PROP_LEPUS_VALUE(
      FiberUpdateListInfo, lepus::Value(fiber_data_source.Resolve()));
  list_container_impl_->ResolveAttribute(*key, value);
  list_container_impl_->PropsUpdateFinish();

  std::vector<std::unique_ptr<MockListItemElement>> items;
  items.reserve(kCount);
  for (int i = 0; i < kCount; ++i) {
    items.emplace_back(std::make_unique<MockListItemElement>(1000 + i));
    items.back()->width_ = 200.f;
    // Mix uniform (50), tall (110), short (30), and zero-height items.
    items.back()->height_ = (i % 7 == 0) ? 110.f
                            : (i % 5 == 0) ? 30.f
                            : (i % 19 == 0) ? 0.f
                                            : 50.f;
  }
  EXPECT_CALL(*mock_list_element_, ComponentAtIndex(_, _, _))
      .WillRepeatedly([&](uint32_t index, int64_t operation_id, bool) {
        auto option = std::make_shared<tasm::PipelineOptions>();
        option->operation_id = operation_id;
        option->has_layout = true;
        list_container_impl_->FinishBindItemHolder(items[index].get(), option);
        return true;
      });
  EXPECT_CALL(*mock_list_element_, EnqueueComponent(_)).WillRepeatedly(Return());

  auto options = std::make_shared<tasm::PipelineOptions>();
  list_container_impl_->OnLayoutChildren(options);

  auto* children_helper = list_container_impl_->list_children_helper();
  auto verify_on_screen_parity = [&](float offset) {
    children_helper->UpdateOnScreenChildren(
        list_layout_manager_->orientation_helper(), offset, true);
    const ItemHolderSet fast_set = children_helper->on_screen_children();
    children_helper->UpdateOnScreenChildren(
        list_layout_manager_->orientation_helper(), offset, false);
    const ItemHolderSet slow_set = children_helper->on_screen_children();
    EXPECT_EQ(fast_set, slow_set);
  };

  // Scroll forward in steps through variable-height items, then back to 0.
  for (float offset : {120.f, 450.f, 1200.f, 2600.f, 1400.f, 300.f, 0.f}) {
    const float prev = list_layout_manager_->content_offset();
    list_container_impl_->ScrollByPlatformContainer(0.f, offset, 0.f, prev);
    verify_on_screen_parity(list_layout_manager_->content_offset());
    // Verify contiguous non-overlapping coordinates across all holders.
    float expected_top = 0.f;
    for (int i = 0; i < kCount; ++i) {
      ItemHolder* holder = list_container_impl_->GetItemHolderForIndex(i);
      ASSERT_NE(holder, nullptr);
      if (i > 0) {
        expected_top += 8.f;
      }
      EXPECT_FLOAT_EQ(holder->top(), expected_top);
      expected_top += holder->height();
    }
  }
}

}  // namespace list
}  // namespace lynx
