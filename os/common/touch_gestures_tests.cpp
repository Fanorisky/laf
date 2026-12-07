// LAF OS Library
// This file is released under the terms of the MIT license.

#include "os/common/touch_gestures.h"

#include <gtest/gtest.h>

#include <algorithm>

namespace {

base::tick_t g_tick;
base::tick_t now() { return g_tick; }

struct MouseEvent {
  os::Event::Type type;
  os::Event::MouseButton button;
};

class GestureDelegate : public os::TouchGestures::Delegate {
public:
  std::vector<MouseEvent> mouse;
  std::vector<gfx::Point> scroll;
  std::vector<float> magnify;
  std::vector<os::TouchGestures::Gesture> gestures;
  bool rightClick = false;
  int haptics = 0;

  void onTouchMouseEvent(os::Event::Type type,
                         const gfx::PointF&,
                         os::Event::MouseButton button) override
  {
    mouse.push_back({ type, button });
  }
  void onTouchScroll(const gfx::PointF&, const gfx::Point& delta) override
  {
    scroll.push_back(delta);
  }
  void onTouchMagnify(const gfx::PointF&, float amount) override { magnify.push_back(amount); }
  void onTouchGesture(os::TouchGestures::Gesture gesture) override { gestures.push_back(gesture); }
  void onTouchLongPress() override { ++haptics; }
  bool onTouchConsumeRightClickMode() override
  {
    const bool result = rightClick;
    rightClick = false;
    return result;
  }
  float touchDp(float value) const override { return value; }
  int touchScale() const override { return 2; }

  int count(os::Event::Type type) const
  {
    return std::count_if(mouse.begin(), mouse.end(),
                         [type](const MouseEvent& event) { return event.type == type; });
  }
};

class TouchGesturesTest : public ::testing::Test {
protected:
  void SetUp() override { g_tick = 1000; }
  GestureDelegate events;
  os::TouchGestures touch{ &events, now };
};

TEST_F(TouchGesturesTest, TapProducesOneClickAndLeaves)
{
  touch.fingerDown(7, { 30, 40 });
  EXPECT_EQ(0, events.count(os::Event::MouseDown));
  touch.fingerUp(7, { 30, 40 });
  EXPECT_EQ(1, events.count(os::Event::MouseDown));
  EXPECT_EQ(1, events.count(os::Event::MouseUp));
  EXPECT_EQ(os::Event::MouseLeave, events.mouse.back().type);
  EXPECT_FALSE(touch.isActive());
}

TEST_F(TouchGesturesTest, CancelReleasesAnActiveDragOnce)
{
  touch.fingerDown(1, { 0, 0 });
  touch.fingerMove(1, { 40, 20 });
  touch.cancel();
  touch.cancel();
  EXPECT_EQ(1, events.count(os::Event::MouseDown));
  EXPECT_EQ(1, events.count(os::Event::MouseUp));
  EXPECT_FALSE(touch.isActive());
}

TEST_F(TouchGesturesTest, UnknownFingerAndDuplicateDownDoNotEndOrPromoteTouch)
{
  touch.fingerDown(1, { 0, 0 });
  touch.fingerDown(1, { 0, 0 });
  touch.fingerUp(99, { 0, 0 });
  EXPECT_TRUE(touch.isActive());
  EXPECT_EQ(0, events.count(os::Event::MouseDown));
  touch.fingerUp(1, { 0, 0 });
  EXPECT_EQ(1, events.count(os::Event::MouseDown));
  EXPECT_TRUE(events.gestures.empty());
}

TEST_F(TouchGesturesTest, LongPressDeadlineRemainsReadyWhenOverdue)
{
  touch.fingerDown(1, { 0, 0 });
  EXPECT_EQ(450, touch.msecsToNextTimer());
  g_tick += 600;
  EXPECT_EQ(0, touch.msecsToNextTimer());
  touch.processTimers();
  EXPECT_EQ(1, events.haptics);
  EXPECT_EQ(-1, touch.msecsToNextTimer());
  touch.processTimers();
  EXPECT_EQ(1, events.haptics);
  touch.fingerUp(1, { 0, 0 });
  EXPECT_EQ(os::Event::RightButton, events.mouse[2].button);
}

TEST_F(TouchGesturesTest, ClockMovingBackDoesNotTriggerLongPress)
{
  touch.fingerDown(1, { 0, 0 });
  g_tick = 500;
  EXPECT_EQ(450, touch.msecsToNextTimer());
  touch.processTimers();
  EXPECT_EQ(0, events.haptics);
}

TEST_F(TouchGesturesTest, TwoAndThreeFingerTapNeverDraw)
{
  touch.fingerDown(1, { 0, 0 });
  touch.fingerDown(2, { 30, 0 });
  touch.fingerUp(2, { 30, 0 });
  touch.fingerUp(1, { 0, 0 });
  ASSERT_EQ(1u, events.gestures.size());
  EXPECT_EQ(os::TouchGestures::Gesture::TwoFingerTap, events.gestures[0]);
  touch.fingerDown(1, { 0, 0 });
  touch.fingerDown(2, { 30, 0 });
  touch.fingerDown(3, { 15, 30 });
  touch.fingerUp(3, { 15, 30 });
  touch.fingerUp(2, { 30, 0 });
  touch.fingerUp(1, { 0, 0 });
  ASSERT_EQ(2u, events.gestures.size());
  EXPECT_EQ(os::TouchGestures::Gesture::ThreeFingerTap, events.gestures[1]);
  EXPECT_EQ(0, events.count(os::Event::MouseDown));
}

TEST_F(TouchGesturesTest, TwoFingerPanUsesSurfaceCoordinatesAndSuppressesTap)
{
  touch.fingerDown(1, { 0, 0 });
  touch.fingerDown(2, { 40, 0 });
  touch.fingerMove(1, { 30, 0 });
  touch.fingerMove(2, { 70, 0 });
  touch.endOfMoveBatch();
  touch.fingerMove(1, { 40, 10 });
  touch.fingerMove(2, { 80, 10 });
  touch.endOfMoveBatch();
  ASSERT_EQ(1u, events.scroll.size());
  EXPECT_EQ(gfx::Point(-5, -5), events.scroll[0]);
  touch.fingerUp(1, { 40, 10 });
  touch.fingerUp(2, { 80, 10 });
  EXPECT_TRUE(events.gestures.empty());
  EXPECT_EQ(0, events.count(os::Event::MouseDown));
}

TEST_F(TouchGesturesTest, PinchAndExplicitRightClickRemainIndependent)
{
  touch.fingerDown(1, { 0, 0 });
  touch.fingerDown(2, { 40, 0 });
  touch.fingerMove(1, { -30, 0 });
  touch.fingerMove(2, { 70, 0 });
  touch.endOfMoveBatch();
  touch.fingerMove(1, { -40, 0 });
  touch.fingerMove(2, { 80, 0 });
  touch.endOfMoveBatch();
  ASSERT_EQ(1u, events.magnify.size());
  EXPECT_NEAR(0.2f, events.magnify[0], 0.0001f);
  touch.cancel();
  events.mouse.clear();
  events.rightClick = true;
  touch.fingerDown(1, { 0, 0 });
  touch.fingerUp(1, { 0, 0 });
  EXPECT_FALSE(events.rightClick);
  EXPECT_EQ(os::Event::RightButton, events.mouse[2].button);
}

} // namespace

int main(int argc, char** argv)
{
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
