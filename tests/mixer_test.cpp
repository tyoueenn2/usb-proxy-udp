#ifdef MOUSE_MIXER_TEST_STUBS
#include "mixer_test_stubs.h"
#else
#include "host-raw-gadget.h"
#endif
#include "mouse_mixer.h"
#include "move_executor.h"
#include "scheduler_wait.h"
#include <poll.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstring>
#include <iostream>
#include <future>
#include <vector>

#ifdef MOUSE_MIXER_TEST_STUBS
void capture_report(unsigned,unsigned,const void*,unsigned){}
#endif
namespace {
uint64_t fake_now=1000000000ull;
uint64_t fake_clock(){return fake_now;}

std::vector<uint8_t> report_descriptor() {
    return {
        0x05,0x01,0x09,0x02,0xa1,0x01,0x85,0x02,0x09,0x01,0xa1,0x00,
        0x05,0x09,0x19,0x01,0x29,0x05,0x15,0x00,0x25,0x01,0x75,0x01,
        0x95,0x05,0x81,0x02,0x75,0x03,0x95,0x01,0x81,0x01,
        0x05,0x01,0x09,0x30,0x09,0x31,0x15,0x81,0x25,0x7f,0x75,0x08,
        0x95,0x02,0x81,0x06,
        0x09,0x38,0x95,0x01,0x81,0x06,
        0x05,0x0c,0x0a,0x38,0x02,0x95,0x01,0x81,0x06,
        0x06,0x00,0xff,0x09,0x01,0x15,0x00,0x26,0xff,0x00,0x75,0x08,
        0x95,0x01,0x81,0x02,0xc0,0xc0
    };
}

struct Fixture {
    static constexpr uint8_t address=0x81;
    thread_info info{};
    TransferQueue<usb_raw_transfer_io> physical_queue;
    std::mutex mutex;std::condition_variable cond;std::atomic<bool> pending{false};
    uint64_t received=0;

    explicit Fixture(uint32_t poll_us=1000) {
        auto descriptor=report_descriptor();learn_mouse_descriptor(7,descriptor.data(),descriptor.size());
        info.ep_num=1;info.endpoint.bEndpointAddress=address;info.data_queue=&physical_queue;
        info.data_mutex=&mutex;info.data_cond=&cond;info.mouse_poll_interval_us=poll_us;
        info.mouse_synthetic_pending=&pending;register_mouse_endpoint(&info,7);
        push_physical(0,0,0,0xa0);auto initial=take();complete(initial);
        take_writer_events();take_writer_overflow();
    }
    ~Fixture(){clear_synthetic_state();unregister_mouse_endpoint(&info);take_writer_events();take_writer_overflow();}

    void push_physical(uint8_t buttons,int x,int y,uint8_t vendor) {
        usb_raw_transfer_io io{};io.inner.ep=1;io.inner.length=7;
        io.data[0]=2;io.data[1]=char(buttons);io.data[2]=char(x);io.data[3]=char(y);
        io.data[4]=0;io.data[5]=0;io.data[6]=char(vendor);
        queue_physical_mouse_report(address,io);++received;
        std::lock_guard<std::mutex> lock(mutex);physical_queue.push_back(io);
    }
    usb_raw_transfer_io take() {
        usb_raw_transfer_io io{};assert(take_mouse_report(address,io));return io;
    }
    void complete(const usb_raw_transfer_io& io,bool success=true,uint64_t advance_ns=0) {
        fake_now+=advance_ns;notify_mouse_report_written(address,io,success);
    }
    static int x(const usb_raw_transfer_io& io){return int8_t(io.data[2]);}
    static int y(const usb_raw_transfer_io& io){return int8_t(io.data[3]);}
    static int wheel(const usb_raw_transfer_io& io){return int8_t(io.data[4]);}
    static int pan(const usb_raw_transfer_io& io){return int8_t(io.data[5]);}
    static uint8_t buttons(const usb_raw_transfer_io& io){return uint8_t(io.data[1])&0x1f;}
    static uint8_t vendor(const usb_raw_transfer_io& io){return uint8_t(io.data[6]);}
    void enqueue(MouseCommand command,uint8_t persistent=0,uint8_t scheduled=0,
                 ReportKind kind=REPORT_MOVEMENT,bool latest=false,uint64_t command_id=0,
                 uint32_t index=0,uint8_t button=0) {
        assert(enqueue_report(command,persistent,scheduled,kind,latest,9,command_id,index,button)==EnqueueResult::Ok);
    }
};

void idle_writer_publication() {
    Fixture f;
    std::unique_lock<std::mutex> lock(f.mutex);
    std::promise<void> started;
    auto ready=started.get_future();
    auto producer=std::async(std::launch::async,[&] {
        MouseCommand motion;motion.x=1;
        started.set_value();
        f.enqueue(motion,0,0,REPORT_MOVEMENT,true);
    });
    ready.wait();
    // The flag must stay false while the writer holds the predicate mutex.
    auto state=producer.wait_for(std::chrono::milliseconds(10));
    bool early=f.pending.load();
    lock.unlock();
    producer.get();
    assert(state==std::future_status::timeout&&!early&&f.pending.load());
    auto report=f.take();
    assert(report.synthetic_x==1);
    f.complete(report);
}

void physical_order_and_fusion() {
    Fixture f;MouseCommand movement;movement.x=10;f.enqueue(movement,0,0,REPORT_MOVEMENT,true);
    f.push_physical(2,5,-2,0xa1);auto fused=f.take();
    assert(fused.mouse_physical&&Fixture::x(fused)==15&&Fixture::y(fused)==-2);
    assert(Fixture::buttons(fused)==2&&fused.data[0]==2&&Fixture::vendor(fused)==0xa1);f.complete(fused);

    for(int i=1;i<=3;++i)f.push_physical(uint8_t(i&1),i,-i,uint8_t(0xb0+i));
    for(int i=1;i<=3;++i) {
        auto io=f.take();assert(io.mouse_physical&&Fixture::x(io)==i&&Fixture::y(io)==-i);
        assert(Fixture::vendor(io)==uint8_t(0xb0+i)&&io.data[0]==2);f.complete(io);
    }
    auto s=endpoint_snapshot();assert(s.physical_received==5&&s.physical_submitted==5);
    assert(s.physical_dx==3&&s.physical_dy==-3&&s.cumulative_x==11&&s.cumulative_y==-8);
}

void independent_button_masks_and_edges() {
    Fixture f;f.push_physical(2,0,0,1);auto right=f.take();f.complete(right);
    f.enqueue({},1,0,REPORT_PERSISTENT);auto persistent=f.take();
    assert(!persistent.mouse_physical&&Fixture::buttons(persistent)==3);f.complete(persistent);
    f.push_physical(0,0,0,2);auto physical_release=f.take();
    assert(Fixture::buttons(physical_release)==1);f.complete(physical_release);

    f.push_physical(2,120,0,3);f.push_physical(2,0,0,4);
    MouseCommand overflow;overflow.x=20;f.enqueue(overflow,0,0,REPORT_PERSISTENT);
    auto release=f.take();assert(release.mouse_physical&&Fixture::x(release)==120&&Fixture::buttons(release)==2);
    f.complete(release);auto retained=f.take();assert(Fixture::x(retained)==20&&Fixture::buttons(retained)==2);f.complete(retained);
    auto s=endpoint_snapshot();assert(s.physical==2&&s.persistent==0&&s.scheduled==0);

    f.push_physical(0,0,0,5);auto up=f.take();f.complete(up);
    f.enqueue({},2,0,REPORT_PERSISTENT);auto hold=f.take();f.complete(hold);
    f.enqueue({},2,1,REPORT_CLICK_PRESS,false,10,0,1);auto press=f.take();
    assert(Fixture::buttons(press)==3&&!press.click_blocked);f.complete(press);
    MouseCommand move;move.x=7;f.enqueue(move,2,1,REPORT_MOVEMENT,true);
    f.push_physical(0,2,0,6);auto during=f.take();assert(Fixture::x(during)==9&&Fixture::buttons(during)==3);f.complete(during);
    f.enqueue({},2,0,REPORT_CLICK_RELEASE,false,10,0,1);auto click_release=f.take();
    assert(Fixture::buttons(click_release)==2);f.complete(click_release);
    s=endpoint_snapshot();assert(s.physical==0&&s.persistent==2&&s.scheduled==0);
}

void overflow_supersession_failure_and_capacity() {
    Fixture f;MouseCommand one;one.x=1;MouseCommand two;two.x=2;
    f.enqueue(one,0,0,REPORT_MOVEMENT,true);f.enqueue(two,0,0,REPORT_MOVEMENT,true);
    assert(endpoint_snapshot().superseded==1&&endpoint_snapshot().synthetic_pending==1);
    auto newest=f.take();assert(Fixture::x(newest)==2);f.complete(newest);

    MouseCommand three;three.x=3;MouseCommand four;four.x=4;
    f.enqueue(three,0,0,REPORT_MOVEMENT,true);f.push_physical(0,1,0,0x21);
    f.enqueue(four,0,0,REPORT_MOVEMENT,true);assert(endpoint_snapshot().synthetic_pending==2);
    auto before_barrier=f.take();assert(before_barrier.mouse_physical&&Fixture::x(before_barrier)==4);f.complete(before_barrier);
    auto after_barrier=f.take();assert(Fixture::x(after_barrier)==4);f.complete(after_barrier);

    f.enqueue({},1,0,REPORT_PERSISTENT);auto failed=f.take();assert(Fixture::buttons(failed)==1);f.complete(failed,false);
    auto state=endpoint_snapshot();assert(state.persistent==0&&state.synthetic_pending==1&&state.writer_failures==1);
    auto retry=f.take();assert(Fixture::buttons(retry)==1);f.complete(retry);
    assert(endpoint_snapshot().persistent==1);

    clear_synthetic_state();
}

void supersession_barriers() {
    auto verify=[](MouseCommand barrier,uint8_t persistent,uint8_t scheduled,ReportKind kind,
                   uint64_t command_id=0,uint8_t button=0) {
        Fixture f;MouseCommand before;before.x=1;MouseCommand after;after.x=2;
        f.enqueue(before,0,0,REPORT_MOVEMENT,true);
        f.enqueue(barrier,persistent,scheduled,kind,false,command_id,0,button);
        f.enqueue(after,persistent,scheduled,REPORT_MOVEMENT,true);
        assert(endpoint_snapshot().synthetic_pending==3);
        auto first=f.take();assert(Fixture::x(first)==1);f.complete(first);
        auto middle=f.take();
        assert(middle.mouse_report_kind==kind&&Fixture::wheel(middle)==barrier.wheel&&
               Fixture::pan(middle)==barrier.pan);
        f.complete(middle);
        auto last=f.take();assert(Fixture::x(last)==2);f.complete(last);
    };

    verify({},1,0,REPORT_PERSISTENT); // persistent button transition
    MouseCommand wheel;wheel.wheel=1;verify(wheel,0,0,REPORT_MOVEMENT);
    MouseCommand pan;pan.pan=-1;verify(pan,0,0,REPORT_MOVEMENT);
    MouseCommand ordered;ordered.x=6;verify(ordered,0,0,REPORT_MOVEMENT); // ASCII-style ordered move
    verify({},0,1,REPORT_CLICK_PRESS,40,1);

    Fixture release;release.enqueue({},0,1,REPORT_CLICK_PRESS,false,41,0,1);
    auto initial_press=release.take();release.complete(initial_press);take_writer_events();
    MouseCommand before;before.x=1;MouseCommand after;after.x=2;
    release.enqueue(before,0,1,REPORT_MOVEMENT,true);
    release.enqueue({},0,0,REPORT_CLICK_RELEASE,false,41,0,1);
    release.enqueue(after,0,0,REPORT_MOVEMENT,true);
    assert(endpoint_snapshot().synthetic_pending==3);
    auto first=release.take();assert(Fixture::x(first)==1);release.complete(first);
    auto edge=release.take();assert(edge.mouse_report_kind==REPORT_CLICK_RELEASE);release.complete(edge);
    auto last=release.take();assert(Fixture::x(last)==2);release.complete(last);
}

void bounded_queue_and_cleanup() {
    Fixture f;
    for(int i=0;i<8;++i){MouseCommand command;command.x=i+1;f.enqueue(command,0,0,REPORT_MOVEMENT,false);}
    MouseCommand ninth;ninth.x=9;
    assert(enqueue_report(ninth,0,0,REPORT_MOVEMENT,false)==EnqueueResult::QueueFull);
    auto first=f.take();f.complete(first);
    assert(enqueue_report(ninth,0,0,REPORT_MOVEMENT,false)==EnqueueResult::Ok);
    clear_synthetic_state();assert(endpoint_snapshot().persistent==0&&endpoint_snapshot().scheduled==0&&
                                   endpoint_snapshot().synthetic_pending==0);
    f.enqueue({},0,1,REPORT_CLICK_PRESS,false,20,0,1);auto press=f.take();f.complete(press);
    assert(endpoint_snapshot().scheduled==1);clear_synthetic_state();
    f.enqueue({},0,0,REPORT_RELEASE_ALL);auto release=f.take();assert(Fixture::buttons(release)==0);f.complete(release,false);
    assert(endpoint_snapshot().scheduled==1);auto retry_release=f.take();f.complete(retry_release);
    assert(endpoint_snapshot().persistent==0&&endpoint_snapshot().scheduled==0);
}

void physical_completion_survives_synthetic_reset() {
    Fixture f;
    f.push_physical(2,0,0,1);auto held=f.take();f.complete(held);
    auto generation=endpoint_snapshot().generation;

    // A queued physical release remains valid when synthetic work is cancelled.
    f.push_physical(0,0,0,2);clear_synthetic_state();
    assert(endpoint_snapshot().generation==generation);
    f.enqueue({},0,0,REPORT_RELEASE_ALL);
    auto physical_release=f.take();assert(physical_release.mouse_physical&&Fixture::buttons(physical_release)==0);
    bool fused_release=physical_release.mouse_report_kind==REPORT_RELEASE_ALL;f.complete(physical_release);
    usb_raw_transfer_io final_release{};
    if(!fused_release) {
        final_release=f.take();assert(!final_release.mouse_physical&&Fixture::buttons(final_release)==0);
        f.complete(final_release);
    }

    // The same accounting holds when the physical report was already taken by the writer.
    f.push_physical(2,0,0,3);auto held_again=f.take();f.complete(held_again);
    f.push_physical(0,0,0,4);auto inflight_release=f.take();
    clear_synthetic_state();f.enqueue({},0,0,REPORT_RELEASE_ALL);
    f.complete(inflight_release);
    final_release=f.take();assert(Fixture::buttons(final_release)==0);f.complete(final_release);

    // A failed physical release must preserve the last host-visible physical hold.
    f.push_physical(2,0,0,5);auto visible_hold=f.take();f.complete(visible_hold);
    f.push_physical(0,0,0,6);auto failed_release=f.take();
    clear_synthetic_state();f.enqueue({},0,0,REPORT_RELEASE_ALL);f.complete(failed_release,false);
    auto preserve_hold=f.take();assert(Fixture::buttons(preserve_hold)==2);f.complete(preserve_hold);
    f.push_physical(0,0,0,7);auto recovered_release=f.take();
    assert(Fixture::buttons(recovered_release)==0);f.complete(recovered_release);
    f.enqueue({},0,0,REPORT_RELEASE_ALL);final_release=f.take();
    assert(Fixture::buttons(final_release)==0);f.complete(final_release);
}

void physical_completion_survives_layout_change() {
    Fixture f;
    f.push_physical(2,0,0,1);auto held=f.take();f.complete(held);

    // A genuine report already submitted to USB remains part of the ordered
    // host-visible state even if the HID protocol changes before completion.
    f.push_physical(0,0,0,2);auto old_layout_release=f.take();
    auto old_generation=old_layout_release.mouse_generation;set_mouse_protocol(7,true);
    assert(endpoint_snapshot().generation!=old_generation);f.complete(old_layout_release);

    // Re-establish report protocol and a current template. The final synthetic
    // release must use the completed physical release rather than resurrecting
    // the prior right-button hold.
    set_mouse_protocol(7,false);f.push_physical(0,0,0,3);auto current=f.take();f.complete(current);
    f.enqueue({},0,0,REPORT_RELEASE_ALL);auto final_release=f.take();
    assert(Fixture::buttons(final_release)==0);f.complete(final_release);
}

void stale_endpoint_completion_is_ignored() {
    Fixture f;
    f.push_physical(2,0,0,1);auto old_endpoint_hold=f.take();
    unregister_mouse_endpoint(&f.info);register_mouse_endpoint(&f.info,7);
    f.push_physical(0,0,0,2);auto replacement_release=f.take();f.complete(replacement_release);

    // A completion from an endpoint registration that has already been replaced
    // cannot overwrite the replacement endpoint's host-visible physical state.
    f.complete(old_endpoint_hold);f.enqueue({},0,0,REPORT_RELEASE_ALL);
    auto final_release=f.take();assert(Fixture::buttons(final_release)==0);f.complete(final_release);
}

void bounded_completion_events() {
    Fixture f;
    for(uint32_t index=0;index<20;++index) {
        f.enqueue({},0,1,REPORT_CLICK_PRESS,false,30,index,1);auto press=f.take();f.complete(press);
        f.enqueue({},0,0,REPORT_CLICK_RELEASE,false,30,index,1);auto release=f.take();f.complete(release);
    }
    auto events=take_writer_events();assert(events.size()==32&&take_writer_overflow());
    assert(!take_writer_overflow());
}

void cadence_fairness_and_residence(uint32_t poll_us) {
    Fixture f(poll_us);MouseCommand large;large.x=1000;f.enqueue(large,0,0,REPORT_MOVEMENT,false);
    unsigned physical_outputs=0,standalone_outputs=0;
    for(unsigned opportunity=0;opportunity<16;++opportunity) {
        bool empty;{std::lock_guard<std::mutex> lock(f.mutex);empty=f.physical_queue.empty();}
        if(empty)f.push_physical(0,127,0,uint8_t(opportunity));
        auto io=f.take();
        if(io.mouse_physical){++physical_outputs;assert(Fixture::x(io)==127);}
        else {++standalone_outputs;assert(io.mouse_standalone);}
        f.complete(io,true,uint64_t(poll_us)*1000);
    }
    assert(standalone_outputs<=4&&physical_outputs>=12);
    auto s=endpoint_snapshot();assert(mouse_residence_p99_ns()<=uint64_t(poll_us)*2000);
    assert(s.physical_submitted+f.physical_queue.size()==f.received);
}
}

void cached_layout_and_residence() {
    Fixture f;
    const auto report=endpoint_snapshot();
    assert(report.ready&&report.supported==0x1f&&report.layout);
    for(uint64_t ns:{100,300,200}) {
        f.push_physical(0,0,0,0xa0);f.complete(f.take(),true,ns);
    }
    assert(mouse_residence_p99_ns()==300);
    assert(endpoint_snapshot().layout==report.layout);
    set_mouse_protocol(7,true);
    const auto invalidated=endpoint_snapshot();
    assert(!invalidated.ready&&!invalidated.layout&&!invalidated.supported);
    assert(mouse_residence_p99_ns()==0);
    usb_raw_transfer_io boot{};boot.inner.length=3;
    seed_mouse_report(Fixture::address,boot);
    const auto seeded=endpoint_snapshot();
    assert(seeded.ready&&seeded.supported==7&&seeded.layout&&seeded.layout!=report.layout);
    set_mouse_protocol(7,false);
    f.push_physical(0,0,0,0xa0);
    const auto restored=endpoint_snapshot();
    assert(restored.ready&&restored.layout==report.layout&&restored.supported==report.supported);
}

void transaction_writer_accounting() {
    using namespace move_protocol;
    {
        Fixture f;MoveExecutor engine;Request r;r.session=50;r.command=60;r.epoch=1;
        r.generation=endpoint_snapshot().generation;r.dx=300;r.dy=-280;r.button=1;r.press_us=1000;
        engine.start(r,endpoint_snapshot(),fake_now);int sumx=0,sumy=0,presses=0,releases=0;
        for(int tick=0;tick<200&&engine.active();++tick){
            assert(!engine.tick(endpoint_snapshot(),fake_now));usb_raw_transfer_io io{};
            f.push_physical(0,0,0,0xa0); // Transactions use every idle physical report's axis capacity.
            if(take_mouse_report(Fixture::address,io)){
                sumx+=io.synthetic_x;sumy+=io.synthetic_y;
                presses+=io.mouse_report_kind==REPORT_TRANSACTION_PRESS;
                releases+=io.mouse_report_kind==REPORT_TRANSACTION_RELEASE;
                f.complete(io);for(const auto& event:take_writer_events())engine.event(event);
            }
            fake_now+=1000000;
        }
        assert(engine.ack().status==Status::Completed&&sumx==0&&sumy==0&&presses==1&&releases==1);
        assert(engine.ack().out_x==300&&engine.ack().return_x==-300&&(engine.ack().flags&6)==6);
    }
    {
        Fixture f;MoveExecutor engine;Request r;r.session=51;r.command=61;r.epoch=1;
        r.generation=endpoint_snapshot().generation;r.dx=300;
        engine.start(r,endpoint_snapshot(),fake_now);engine.tick(endpoint_snapshot(),fake_now);
        auto first=f.take();assert(first.synthetic_x==127);f.complete(first);
        for(const auto& event:take_writer_events())engine.event(event);
        assert(engine.ack().out_x==127&&engine.ack().residual_x==127);
        auto second=f.take();f.complete(second,false);
        for(const auto& event:take_writer_events())engine.event(event);
        assert(engine.ack().status==Status::WriterFailed&&engine.ack().out_x==127&&(engine.ack().flags&1));
    }
    {
        Fixture f;MoveExecutor engine;Request r;r.session=52;r.command=62;r.epoch=1;r.dx=10;
        r.generation=endpoint_snapshot().generation;
        engine.start(r,endpoint_snapshot(),fake_now);engine.tick(endpoint_snapshot(),fake_now);
        f.push_physical(0,5,0,0xa0);auto io=f.take();assert(io.mouse_physical&&io.synthetic_x==0);f.complete(io);
        assert(engine.tick(endpoint_snapshot(),fake_now)&&engine.ack().status==Status::Interrupted);
        assert(engine.ack().out_x==0); // Genuine physical motion never enters the inverse ledger.
    }
}

void scheduler_deadlines_and_notifications() {
    Fixture f;
    auto wake=std::make_shared<SchedulerEvent>();
    auto subscription=subscribe_mouse_scheduler([wake] {
        // The callback may take the registry lock.
        (void)endpoint_snapshot();
        wake->signal();
    });
    assert(wake->fd()>=0);
    auto readable=[&] {
        pollfd fd{wake->fd(),POLLIN,0};
        return poll(&fd,1,0)==1&&(fd.revents&POLLIN);
    };
    auto drain=[&] {assert(readable());consume_scheduler_fd(wake->fd());assert(!readable());};

    using namespace move_protocol;
    Request request;
    request.session=100;request.command=1;request.budget_us=50000;
    request.generation=endpoint_snapshot().generation;
    request.dx=1;request.settle_us=300;request.return_us=200;
    MoveExecutor mover;
    mover.start(request,endpoint_snapshot(),fake_now);

    MouseCommand movement;movement.x=1;
    while(enqueue_report(movement,0,0,REPORT_MOVEMENT,false)==EnqueueResult::Ok){}
    assert(mover.next_deadline(fake_now)==fake_now);
    assert(!mover.tick(endpoint_snapshot(),fake_now));
    assert(mover.next_deadline(fake_now)==fake_now+1000000);
    assert(!readable());

    f.complete(f.take());
    drain(); // A capacity notification sent before poll is still readable.
    mover.writer_progress();
    assert(mover.next_deadline(fake_now)==fake_now);
    assert(!mover.tick(endpoint_snapshot(),fake_now));
    assert(mover.next_deadline(fake_now)==fake_now+50000000);
    while(endpoint_snapshot().synthetic_pending)f.complete(f.take());
    drain();
    for(const auto& event:take_writer_events())mover.event(event);
    assert(mover.next_deadline(fake_now)==fake_now+300000);
    fake_now+=300000;
    assert(!mover.tick(endpoint_snapshot(),fake_now));
    assert(mover.next_deadline(fake_now)==fake_now+200000);

    f.push_physical(0,1,0,0xa0);
    drain();
    assert(mover.tick(endpoint_snapshot(),fake_now)&&mover.ack().status==Status::Interrupted);
    assert(mover.next_deadline(fake_now)==UINT64_MAX);
    set_mouse_protocol(7,true);
    drain();

    SchedulerTimer timer;
    assert(timer.fd()>=0&&timer.arm(1)); // A monotonic deadline already in the past.
    pollfd timer_ready{timer.fd(),POLLIN,0};
    assert(poll(&timer_ready,1,1000)==1&&(timer_ready.revents&POLLIN));
    timer.consume();
    assert(timer.arm(UINT64_MAX)&&poll(&timer_ready,1,0)==0);
    subscription.reset();
    set_mouse_protocol(7,false);
    assert(!readable());
}

void physical_report_history() {
    Fixture f;
    mouse_history::Reply history;
    assert(!physical_mouse_history(history));
    fake_now += (mouse_history::samples - 1) * mouse_history::tick_ns;
    f.push_physical(0, 3, -1, 0xa0);
    f.complete(f.take());
    f.push_physical(0, 2, -2, 0xa0);
    f.complete(f.take());
    fake_now += 2 * mouse_history::tick_ns;
    f.push_physical(0, 9, 5, 0xa0);
    f.complete(f.take());
    assert(physical_mouse_history(history));
    assert(history.end_ms == fake_now / mouse_history::tick_ns);
    assert((history.trace[history.trace.size() - 2] == std::array<int, 2>{5, -3}));
    assert((history.trace.back() == std::array<int, 2>{0, 0}));
    fake_now += mouse_history::tick_ns;
    assert(physical_mouse_history(history));
    assert((history.trace.back() == std::array<int, 2>{9, 5}));
    f.info.mouse_poll_interval_us = 2000;
    assert(!physical_mouse_history(history));
    set_mouse_protocol(7, true);
    assert(!physical_mouse_history(history));
    set_mouse_protocol(7, false);
}

void steering_rotates_the_physical_report() {
    Fixture f;
    auto physical=[&](int x,int y,uint8_t buttons=0) {
        f.push_physical(buttons,x,y,0xa0);
        auto io=f.take();
        assert(io.mouse_physical&&io.synthetic_item_id==0);
        assert(io.physical_x==x&&io.physical_y==y&&Fixture::buttons(io)==buttons);
        f.complete(io);
        return std::pair<int,int>{Fixture::x(io),Fixture::y(io)};
    };
    mouse_history::Steering plan;
    plan.session=1;plan.token=2;plan.epoch=3;plan.generation=endpoint_snapshot().generation;
    plan.angle_cdeg=500;plan.aim={10000,0};plan.tangent={9000,1000};
    auto update_plan=[&] {
        plan.sample_ms=fake_now/mouse_history::tick_ns;
        plan.expires_ms=plan.sample_ms+20;
        assert(set_mouse_steering(plan));
    };
    physical(100,0);
    update_plan();
    auto bent=physical(100,0,2);
    assert(bent.second>0&&bent.second<=9);
    assert(std::abs(std::hypot(bent.first,bent.second)-100)<=.71);
    assert((physical(0,0,2)==std::pair<int,int>{0,0}));
    assert((physical(100,10,2)==std::pair<int,int>{100,10}));
    assert((physical(100,0,2)==std::pair<int,int>{100,0}));
    assert(!set_mouse_steering(plan)); // A request based on data before the turn is stale.
    fake_now+=1000000;
    physical(100,0);
    update_plan();
    fake_now+=21000000;
    assert((physical(100,0)==std::pair<int,int>{100,0}));
    update_plan();
    plan.angle_cdeg=0;
    assert(set_mouse_steering(plan));
    assert((physical(100,0)==std::pair<int,int>{100,0}));
}

void inner_steering_redirects_reversed_reports() {
    Fixture f;
    auto physical=[&](int x,int y) {
        f.push_physical(2,x,y,0xa0);
        auto io=f.take();
        assert(io.mouse_physical&&io.synthetic_item_id==0);
        assert(io.physical_x==x&&io.physical_y==y&&Fixture::buttons(io)==2);
        assert(Fixture::vendor(io)==0xa0);
        f.complete(io);
        return std::pair<int,int>{Fixture::x(io),Fixture::y(io)};
    };
    using Mode=mouse_history::SteeringMode;
    mouse_history::Steering plan;
    plan.session=1;plan.token=2;plan.epoch=3;plan.generation=endpoint_snapshot().generation;
    plan.angle_cdeg=9000;plan.mode=Mode::inner;plan.aim={10000,0};plan.tangent={8000,6000};
    auto install=[&] {
        plan.sample_ms=fake_now/mouse_history::tick_ns;
        plan.expires_ms=plan.sample_ms+20;
        auto packet=mouse_history::packet(plan);
        mouse_history::Steering decoded;
        assert(mouse_history::parse_steering(packet.data(),packet.size(),decoded)&&decoded.mode==plan.mode);
        assert(set_mouse_steering(decoded));
        packet[6]=3;
        assert(!mouse_history::parse_steering(packet.data(),packet.size(),decoded));
    };
    physical(0,0);
    install(); // Inner steering can be ready before the user starts moving.
    assert((physical(-100,0)==std::pair<int,int>{80,60}));
    assert((physical(0,-100)==std::pair<int,int>{80,60}));
    assert((physical(0,0)==std::pair<int,int>{0,0}));
    assert(endpoint_snapshot().physical==2);
    fake_now+=21000000;
    assert((physical(-100,0)==std::pair<int,int>{-100,0}));
    plan.mode=Mode::hold;plan.aim={};plan.tangent={};
    install();
    assert((physical(-100,50)==std::pair<int,int>{0,0}));
    clear_mouse_steering();
    assert((physical(-100,50)==std::pair<int,int>{-100,50}));
}

void guidance_keeps_the_hand_in_control() {
    Fixture f;
    auto physical=[&](uint8_t buttons,int x,int y) {
        f.push_physical(buttons,x,y,0xa1);
        auto io=f.take();
        assert(io.mouse_physical&&io.physical_x==x&&io.physical_y==y&&Fixture::buttons(io)==buttons);
        f.complete(io);
        return std::pair<int,int>{Fixture::x(io),Fixture::y(io)};
    };
    mouse_guidance::Plan plan;
    plan.session=1;plan.epoch=3;plan.generation=endpoint_snapshot().generation;
    plan.engagement=1;plan.activation=2;
    plan.advice={10,0,10'000,0,100,0,0};
    auto install=[&] {
        ++plan.token;
        plan.expires_ns=fake_now+20'000'000;
        auto wire=mouse_guidance::packet(plan);
        mouse_guidance::Plan decoded;
        assert(mouse_guidance::parse(wire.data(),wire.size(),decoded)&&set_mouse_guidance(decoded));
    };
    physical(2,0,0);
    install();
    const auto approach=physical(2,8,10);
    assert(approach.first>8&&approach.first<=10&&approach.second==10);
    assert((physical(2,10,0)==std::pair<int,int>{10,0}));
    assert((physical(2,0,8)==std::pair<int,int>{0,8}));
    plan.advice={0,20,10'000,0,1000,1,0};
    install();
    assert((physical(2,-5,3)==std::pair<int,int>{-4,3}));
    assert((physical(2,-5,3)==std::pair<int,int>{-4,3}));
    for(int i=0;i<6;++i)
        assert((physical(2,-1,0)==std::pair<int,int>{-1,0}));
    fake_now+=40'000'000;
    install();
    usb_raw_transfer_io none{};
    assert(!f.pending&&!take_mouse_report(Fixture::address,none));
    assert((physical(2,-5,3)==std::pair<int,int>{-5,3}));

    // A local release cancels before Receiver sees telemetry and fences delayed advice.
    physical(0,0,0);
    physical(2,0,0);
    fake_now+=40'000'000;
    install();
    assert(!f.pending);
    plan.engagement=plan.token+1;
    install();
    assert(f.pending);
    auto idle=f.take();
    assert(!idle.mouse_physical&&Fixture::x(idle)==1&&Fixture::y(idle)==0&&Fixture::buttons(idle)==2);
    f.complete(idle);
    assert(!f.pending&&!take_mouse_report(Fixture::address,none));

    fake_now+=20'000'000;
    install();
    assert(f.pending);
    physical(2,3,0);
    assert(!f.pending&&!take_mouse_report(Fixture::address,none));
    fake_now+=36'000'000;
    install();
    assert(f.pending);
    fake_now+=21'000'000;
    assert(!take_mouse_report(Fixture::address,none)&&!f.pending);
    install();
    physical(0,0,0);
    physical(2,0,0);
    install();
    assert(!f.pending&&!take_mouse_report(Fixture::address,none));

    plan.engagement=plan.token+1;
    install();
    assert(f.pending);
    // Some mice send unchanged reports while still. The idle step keeps that report's fields.
    assert((physical(2,0,0)==std::pair<int,int>{1,0}));
    assert(!f.pending&&!take_mouse_report(Fixture::address,none));

    plan.advice={0,20,0,0,1000,0,0};
    install();
    for(int i=0;i<20;++i)
        physical(2,i%2?1:-1,0);
    fake_now+=40'000'000;
    plan.advice={0,20,10'000,0,1000,1,0};
    install();
    assert(f.pending); // Opposite counts at the center cancel out as displacement.

    mouse_guidance::Plan cancel;
    cancel.session=plan.session;cancel.generation=plan.generation;
    assert(set_mouse_guidance(cancel)&&!f.pending);
    physical(0,0,0);
    physical(2,0,0);
    install();
    assert(!f.pending); // A release while the target was lost still fences this engagement.
}

int main() {
    set_mouse_mixer_clock_for_test(fake_clock);
    idle_writer_publication();
    transaction_writer_accounting();
    scheduler_deadlines_and_notifications();
    physical_order_and_fusion();independent_button_masks_and_edges();
    overflow_supersession_failure_and_capacity();supersession_barriers();
    bounded_queue_and_cleanup();physical_completion_survives_synthetic_reset();
    physical_completion_survives_layout_change();stale_endpoint_completion_is_ignored();
    bounded_completion_events();
    cached_layout_and_residence();
    physical_report_history();
    steering_rotates_the_physical_report();
    inner_steering_redirects_reversed_reports();
    guidance_keeps_the_hand_in_control();
    cadence_fairness_and_residence(8000);cadence_fairness_and_residence(1000);cadence_fairness_and_residence(125);
    set_mouse_mixer_clock_for_test(nullptr);
    std::cout<<"Mixer ordering, fusion, masks, overflow, retries, bounds, fairness and fake cadences passed\n";
}
