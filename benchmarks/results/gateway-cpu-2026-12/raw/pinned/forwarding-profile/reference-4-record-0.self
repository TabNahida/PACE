# To display the perf.data header info, please use --header/--header-only options.
#
#
# Total Lost Samples: 0
#
# Samples: 8K of event 'cycles'
# Event count (approx.): 21088154888
#
# Overhead  Command          Shared Object        Symbol                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         
# ........  ...............  ...................  ......................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................
#
     4.29%  pace_http_gatew  [kernel.kallsyms]    [k] entry_SYSRETQ_unsafe_stack
     1.86%  pace_http_gatew  libc.so.6            [.] malloc
     1.83%  pace_http_gatew  [kernel.kallsyms]    [k] rep_movs_alternative
     1.74%  pace_http_gatew  [kernel.kallsyms]    [k] syscall_return_via_sysret
     1.54%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_ack
     1.43%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::parse_framing(pace::http::header_map const&, std::basic_string_view<char, std::char_traits<char> >, bool, bool)
     1.41%  pace_http_gatew  [kernel.kallsyms]    [k] entry_SYSCALL_64
     1.40%  pace_http_gatew  pace_http_gateway    [.] pace::http::request::request(pace::http::request&&)
     1.30%  pace_http_gatew  pace_http_gateway    [.] pace::http::reverse_proxy::implementation::serve(pace::http::reverse_proxy::implementation::serve(std::shared_ptr<pace::http::reverse_proxy::implementation>, pace::http::request, pace::http::body_reader*, pace::http::body_writer*, bool*)::_ZN4pace4http13reverse_proxy14implementation5serveESt10shared_ptrIS2_ENS0_7requestEPNS0_11body_readerEPNS0_11body_writerEPb.Frame*) [clone .actor]
     1.28%  pace_http_gatew  [kernel.kallsyms]    [k] fdget
     1.17%  pace_http_gatew  libc.so.6            [.] cfree
     1.01%  pace_http_gatew  [kernel.kallsyms]    [k] skb_release_data
     0.99%  pace_http_gatew  [kernel.kallsyms]    [k] __raw_callee_save___pv_queued_spin_unlock
     0.94%  pace_http_gatew  [kernel.kallsyms]    [k] _raw_spin_lock_irqsave
     0.89%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_sendmsg_locked
     0.87%  pace_http_gatew  pace_http_gateway    [.] pace::tcp::stream::read_impl(pace::tcp::stream::read_impl<false>(std::span<std::byte, 18446744073709551615ul>, bool)::_ZN4pace3tcp6stream9read_implILb0EEENS_4taskINSt11conditionalIXT_ENS_6resultImEEmE4typeEEESt4spanISt4byteLm18446744073709551615EEb.Frame*) [clone .actor]
     0.86%  pace_http_gatew  [kernel.kallsyms]    [k] __tcp_transmit_skb
     0.85%  pace_http_gatew  [kernel.kallsyms]    [k] skb_defer_free_flush
     0.82%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::strip_headers(pace::http::header_map&, bool, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >*)
     0.79%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::read_head(pace::http::(anonymous namespace)::read_head<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http::limits, bool*, bool*)::_ZN4pace4http12_GLOBAL__N_19read_headINS_3tcp6streamEEENS_4taskISt8optionalISt17basic_string_viewIcSt11char_traitsIcEEEEERT_RNSt7__cxx1112basic_stringIcS9_SaIcEEENS0_6limitsEPbSL_.Frame*) [clone .actor]
     0.78%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::read_response(pace::http::(anonymous namespace)::read_response<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http::limits, std::basic_string_view<char, std::char_traits<char> >, bool, bool*, std::function<pace::task<void> (pace::http::response const&)> const&)::_ZN4pace4http12_GLOBAL__N_113read_responseINS_3tcp6streamEEENS_4taskINS0_8responseEEERT_RNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEENS0_6limitsESt17basic_string_viewIcSD_EbPbRKSt8functionIFNS5_IvEERKS6_EE.Frame*) [clone .actor]
     0.77%  pace_http_gatew  [kernel.kallsyms]    [k] do_epoll_ctl_file
     0.75%  pace_http_gatew  pace_http_gateway    [.] pace::cancellation_registration::~cancellation_registration()
     0.71%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::serve_stream(pace::http::(anonymous namespace)::serve_stream<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http::(anonymous namespace)::parsed_request&, std::function<pace::task<void> (pace::http::request, pace::http::body_reader&, pace::http::body_writer&)> const&, pace::http::limits, std::optional<unsigned long>, bool, bool&, pace::http::(anonymous namespace)::phase_deadline&, std::chrono::duration<long, std::ratio<1l, 1000l> >)::_ZN4pace4http12_GLOBAL__N_112serve_streamINS_3tcp6streamEEENS_4taskIbEERT_RNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEERNS1_14parsed_requestERKSt8functionIFNS5_IvEENS0_7requestERNS0_11body_readerERNS0_11body_writerEEENS0_6limitsESt8optionalImEbRbRNS1_14phase_deadlineENSt6chrono8durationIlSt5ratioILl1ELl1000EEEE.Frame*) [clone .actor]
     0.64%  pace_http_gatew  [vdso]               [.] 0x000000000000092e
     0.64%  pace_http_gatew  [kernel.kallsyms]    [k] clear_highpages_kasan_tagged
     0.61%  pace_http_gatew  pace_http_gateway    [.] pace::http::header_scan::parse_fields(pace::http::header_map&, std::basic_string_view<char, std::char_traits<char> >, unsigned long)
     0.60%  pace_http_gatew  pace_http_gateway    [.] pace::task<void> std::__invoke_impl<pace::task<void>, pace::http::reverse_proxy::as_handler() const::{lambda(pace::http::request, pace::http::body_reader&, pace::http::body_writer&)#1}&, pace::http::request, pace::http::body_reader&, pace::http::body_writer&>(std::__invoke_other, pace::http::reverse_proxy::as_handler() const::{lambda(pace::http::request, pace::http::body_reader&, pace::http::body_writer&)#1}&, pace::http::request&&, pace::http::body_reader&, pace::http::body_writer&) [clone .isra.0]
     0.60%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::arm(pace::io_context::io_awaiter&, std::__n4861::coroutine_handle<void>)
     0.58%  pace_http_gatew  [kernel.kallsyms]    [k] ip_finish_output2
     0.57%  pace_http_gatew  pace_http_gateway    [.] std::_Sp_counted_base<(__gnu_cxx::_Lock_policy)2>::_M_release()
     0.57%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::encode_response(pace::http::response const&, bool, bool, bool, std::optional<unsigned long>, bool) [clone .isra.0]
     0.56%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::process_connection(pace::http::(anonymous namespace)::process_connection<pace::tcp::stream, std::function<pace::task<pace::http::response> (pace::http::request)> >(pace::tcp::stream&, std::function<pace::task<pace::http::response> (pace::http::request)> const&, pace::http::server_options const&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >, pace::deadline)::_ZN4pace4http12_GLOBAL__N_118process_connectionINS_3tcp6streamESt8functionIFNS_4taskINS0_8responseEEENS0_7requestEEEEENS6_IvEERT_RKT0_RKNS0_14server_optionsENSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEENS_8deadlineE.Frame*) [clone .actor]
     0.54%  pace_http_gatew  [kernel.kallsyms]    [k] __netif_receive_skb_core.constprop.0
     0.54%  pace_http_gatew  pace_http_gateway    [.] pace::http::basic_client<pace::tcp::stream>::send_impl(pace::http::basic_client<pace::tcp::stream>::send_impl(pace::http::request const&, bool*, std::function<pace::task<void> (pace::http::response const&)> const&)::_ZN4pace4http12basic_clientINS_3tcp6streamEE9send_implERKNS0_7requestEPbRKSt8functionIFNS_4taskIvEERKNS0_8responseEEE.Frame*) [clone .actor]
     0.54%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_recvmsg_locked
     0.53%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::parse_field(std::basic_string_view<char, std::char_traits<char> >)
     0.52%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::read_request_head(pace::http::(anonymous namespace)::read_request_head<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http::limits, bool&)::_ZN4pace4http12_GLOBAL__N_117read_request_headINS_3tcp6streamEEENS_4taskISt8optionalINS1_14parsed_requestEEEERT_RNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEENS0_6limitsERb.Frame*) [clone .actor]
     0.52%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::valid_token(std::basic_string_view<char, std::char_traits<char> >)
     0.51%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::strip_headers(pace::http::header_map&, bool, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >*)::{lambda(pace::http::header_field const&)#1}::operator()(pace::http::header_field const&) const
     0.51%  pace_http_gatew  [kernel.kallsyms]    [k] fput
     0.49%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::run_loop()
     0.48%  pace_http_gatew  pace_http_gateway    [.] pace::tcp::stream::write_impl(pace::tcp::stream::write_impl<false>(std::span<std::byte const, 18446744073709551615ul>)::_ZN4pace3tcp6stream10write_implILb0EEENS_4taskINSt11conditionalIXT_ENS_6resultIvEEvE4typeEEESt4spanIKSt4byteLm18446744073709551615EE.Frame*) [clone .actor]
     0.48%  pace_http_gatew  pace_http_gateway    [.] pace::http::reverse_proxy::implementation::exchange(pace::http::reverse_proxy::implementation::exchange(pace::http::reverse_proxy::implementation::worker_state&, unsigned long, pace::http::request, std::function<pace::task<void> (pace::http::response const&)> const&)::_ZN4pace4http13reverse_proxy14implementation8exchangeERNS2_12worker_stateEmNS0_7requestERKSt8functionIFNS_4taskIvEERKNS0_8responseEEE.Frame*) [clone .actor]
     0.47%  pace_http_gatew  [kernel.kallsyms]    [k] __memcg_slab_post_alloc_hook
     0.47%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::encode_request(pace::http::request const&, bool)
     0.46%  pace_http_gatew  [kernel.kallsyms]    [k] kmem_cache_alloc_node_noprof
     0.45%  pace_http_gatew  [kernel.kallsyms]    [k] pvclock_clocksource_read_nowd
     0.45%  pace_http_gatew  [kernel.kallsyms]    [k] aa_inet_msg_perm
     0.45%  pace_http_gatew  [kernel.kallsyms]    [k] __inet_lookup_established
     0.44%  pace_http_gatew  [kernel.kallsyms]    [k] sock_poll
     0.44%  pace_http_gatew  pace_http_gateway    [.] std::__n4861::coroutine_handle<void> pace::task<pace::http::response>::awaiter::await_suspend<pace::task<pace::http::response>::promise_type>(std::__n4861::coroutine_handle<pace::task<pace::http::response>::promise_type>)
     0.44%  pace_http_gatew  [kernel.kallsyms]    [k] kmem_cache_alloc_noprof
     0.44%  pace_http_gatew  [kernel.kallsyms]    [k] __sys_sendto
     0.43%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_rcv_established
     0.42%  pace_http_gatew  [kernel.kallsyms]    [k] native_write_msr
     0.41%  pace_http_gatew  [kernel.kallsyms]    [k] net_rx_action
     0.41%  pace_http_gatew  [kernel.kallsyms]    [k] _raw_spin_lock
     0.40%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::cancellation_handle::cancel()
     0.40%  pace_http_gatew  [kernel.kallsyms]    [k] __dev_queue_xmit
     0.39%  pace_http_gatew  pace_http_gateway    [.] pace::http::request::~request()
     0.38%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::timer_handle::cancel()
     0.36%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::serve_stream<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http::(anonymous namespace)::parsed_request&, std::function<pace::task<void> (pace::http::request, pace::http::body_reader&, pace::http::body_writer&)> const&, pace::http::limits, std::optional<unsigned long>, bool, bool&, pace::http::(anonymous namespace)::phase_deadline&, std::chrono::duration<long, std::ratio<1l, 1000l> >)::{lambda(pace::http::response, std::optional<unsigned long>, bool)#1}::operator()(pace::http::(anonymous namespace)::serve_stream<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http::(anonymous namespace)::parsed_request&, std::function<pace::task<void> (pace::http::request, pace::http::body_reader&, pace::http::body_writer&)> const&, pace::http::limits, std::optional<unsigned long>, bool, bool&, pace::http::(anonymous namespace)::phase_deadline&, std::chrono::duration<long, std::ratio<1l, 1000l> >)::{lambda(pace::http::response, std::optional<unsigned long>, bool)#1}::operator()(pace::http::response, std::optional<unsigned long>, bool) const::_ZZN4pace4http12_GLOBAL__N_112serve_streamINS_3tcp6streamEEENS_4taskIbEERT_RNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEERNS1_14parsed_requestERKSt8functionIFNS5_IvEENS0_7requestERNS0_11body_readerERNS0_11body_writerEEENS0_6limitsESt8optionalImEbRbRNS1_14phase_deadlineENSt6chrono8durationIlSt5ratioILl1ELl1000EEEEENKUlNS0_8responseESV_bE_clES14_SV_b.Frame*) [clone .actor]
     0.36%  pace_http_gatew  [kernel.kallsyms]    [k] do_syscall_64
     0.36%  pace_http_gatew  [kernel.kallsyms]    [k] __rcu_read_unlock
     0.35%  pace_http_gatew  pace_http_gateway    [.] pace::http::reverse_proxy::implementation::serve_stream(pace::http::reverse_proxy::implementation::serve_stream(std::shared_ptr<pace::http::reverse_proxy::implementation>, pace::http::request, pace::http::body_reader&, pace::http::body_writer&)::_ZN4pace4http13reverse_proxy14implementation12serve_streamESt10shared_ptrIS2_ENS0_7requestERNS0_11body_readerERNS0_11body_writerE.Frame*) [clone .actor]
     0.35%  pace_http_gatew  pace_http_gateway    [.] pace::task<pace::http::response>::promise_type::~promise_type()
     0.34%  pace_http_gatew  [kernel.kallsyms]    [k] sock_def_readable
     0.34%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_event_new_data_sent
     0.34%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::append(char const*, unsigned long)
     0.33%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_write_xmit
     0.33%  pace_http_gatew  [kernel.kallsyms]    [k] skb_attempt_defer_free
     0.33%  pace_http_gatew  pace_http_gateway    [.] pace::http::buffered_response_start::buffered_response_start<pace::http::(anonymous namespace)::serve_stream<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http::(anonymous namespace)::parsed_request&, std::function<pace::task<void> (pace::http::request, pace::http::body_reader&, pace::http::body_writer&)> const&, pace::http::limits, std::optional<unsigned long>, bool, bool&, pace::http::(anonymous namespace)::phase_deadline&, std::chrono::duration<long, std::ratio<1l, 1000l> >)::{lambda(pace::http::response, std::optional<unsigned long>, bool)#1}>(pace::tcp::stream&)::{lambda(void*, pace::http::response, std::optional<unsigned long>, bool)#1}::operator()(void*, pace::http::response, std::optional<unsigned long>, bool) const [clone .constprop.0]
     0.32%  pace_http_gatew  pace_http_gateway    [.] pace::ascii::iequals(std::basic_string_view<char, std::char_traits<char> >, std::basic_string_view<char, std::char_traits<char> >)
     0.32%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::on_cancel(pace::cancellation_token, pace::unique_function<void (std::error_code)>)
     0.32%  pace_http_gatew  pace_http_gateway    [.] pace::http::basic_client<pace::tcp::stream>::send(pace::http::basic_client<pace::tcp::stream>::send(pace::http::request, std::function<pace::task<void> (pace::http::response const&)>)::_ZN4pace4http12basic_clientINS_3tcp6streamEE4sendENS0_7requestESt8functionIFNS_4taskIvEERKNS0_8responseEEE.Frame*) [clone .actor]
     0.32%  pace_http_gatew  [vdso]               [.] __vdso_clock_gettime
     0.32%  pace_http_gatew  pace_http_gateway    [.] pace::cancellation_token::error() const
     0.32%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::request_body_cursor<pace::tcp::stream>::read(pace::http::(anonymous namespace)::request_body_cursor<pace::tcp::stream>::read()::_ZN4pace4http12_GLOBAL__N_119request_body_cursorINS_3tcp6streamEE4readEv.Frame*) [clone .actor]
     0.31%  pace_http_gatew  libc.so.6            [.] pthread_mutex_lock
     0.31%  pace_http_gatew  [kernel.kallsyms]    [k] __pv_queued_spin_lock_slowpath
     0.30%  pace_http_gatew  [kernel.kallsyms]    [k] ip_rcv_finish_core
     0.30%  pace_http_gatew  [kernel.kallsyms]    [k] __account_obj_stock
     0.30%  pace_http_gatew  [kernel.kallsyms]    [k] __virt_addr_valid
     0.29%  pace_http_gatew  pace_http_gateway    [.] pace::task<pace::http::response>::awaiter::await_resume()
     0.29%  pace_http_gatew  [kernel.kallsyms]    [k] __sys_recvfrom
     0.29%  pace_http_gatew  pace_http_gateway    [.] pace::promise_base::operator new(unsigned long)
     0.29%  pace_http_gatew  libc.so.6            [.] __send
     0.29%  pace_http_gatew  pace_http_gateway    [.] pace::http::router::stream_in_host(pace::http::request const&) const
     0.29%  pace_http_gatew  [kernel.kallsyms]    [k] _raw_spin_lock_irq
     0.29%  pace_http_gatew  [kernel.kallsyms]    [k] memset_orig
     0.28%  pace_http_gatew  [kernel.kallsyms]    [k] kvm_clock_get_cycles
     0.28%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_v4_rcv
     0.27%  pace_http_gatew  [kernel.kallsyms]    [k] entry_SYSCALL_64_safe_stack
     0.27%  pace_http_gatew  pace_http_gateway    [.] pace::http::basic_client<pace::tcp::stream>::send(pace::http::request, std::function<pace::task<void> (pace::http::response const&)>)
     0.27%  pace_http_gatew  [kernel.kallsyms]    [k] __alloc_skb
     0.27%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_ack_update_rtt
     0.27%  pace_http_gatew  [kernel.kallsyms]    [k] x64_sys_call
     0.27%  pace_http_gatew  [kernel.kallsyms]    [k] kmem_cache_free
     0.27%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_rearm_rto
     0.27%  pace_http_gatew  [kernel.kallsyms]    [k] ep_poll_callback
     0.26%  pace_http_gatew  [kernel.kallsyms]    [k] ip_finish_output
     0.26%  pace_http_gatew  pace_http_gateway    [.] std::__shared_count<(__gnu_cxx::_Lock_policy)2>::__shared_count(std::__shared_count<(__gnu_cxx::_Lock_policy)2> const&)
     0.26%  pace_http_gatew  pace_http_gateway    [.] pace::scoped_operation(pace::scoped_operation<pace::with_options<pace::http::response>(pace::task<pace::http::response>, pace::operation_options)::{lambda()#1}>(pace::with_options<pace::http::response>(pace::task<pace::http::response>, pace::operation_options)::{lambda()#1}, pace::operation_options)::_ZN4pace16scoped_operationIZNS_12with_optionsINS_4http8responseEEEDaNS_4taskIT_EENS_17operation_optionsEEUlvE_EENS4_INS_12entry_access11task_resultIDTclsrS9_6invokecl7declvalIRS5_EEclL_ZSt7declvalIRNS_10io_contextEEDTcl9__declvalIS5_ELi0EEEvEEEEE4typeEEES5_S7_.Frame*) [clone .actor]
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] __check_object_size
     0.25%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::append(char const*)
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_poll
     0.24%  pace_http_gatew  [kernel.kallsyms]    [k] __ip_queue_xmit
     0.24%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_update_pacing_rate
     0.24%  pace_http_gatew  [kernel.kallsyms]    [k] fpregs_assert_state_consistent
     0.23%  pace_http_gatew  [kernel.kallsyms]    [k] __wake_up_common
     0.23%  pace_http_gatew  pace_http_gateway    [.] pace::cancellation_registration::cancellation_registration(pace::cancellation_token const&, pace::unique_function<void ()>)
     0.23%  pace_http_gatew  [kernel.kallsyms]    [k] __skb_datagram_iter
     0.23%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_queue_rcv
     0.23%  pace_http_gatew  libc.so.6            [.] 0x000000000009eb09
     0.22%  pace_http_gatew  [kernel.kallsyms]    [k] mod_memcg_state
     0.22%  pace_http_gatew  [kernel.kallsyms]    [k] skb_clone
     0.22%  pace_http_gatew  libstdc++.so.6.0.33  [.] std::_Rb_tree_rebalance_for_erase(std::_Rb_tree_node_base*, std::_Rb_tree_node_base&)
     0.22%  pace_http_gatew  [kernel.kallsyms]    [k] ep_remove
     0.21%  pace_http_gatew  [kernel.kallsyms]    [k] loopback_xmit
     0.21%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::_M_dispose()
     0.21%  pace_http_gatew  [kernel.kallsyms]    [k] kfree
     0.21%  pace_http_gatew  pace_http_gateway    [.] pace::http::response::~response()
     0.21%  pace_http_gatew  [kernel.kallsyms]    [k] cubictcp_acked
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] sock_rfree
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] skb_clone_tx_timestamp
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] sk_filter_trim_cap
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] try_charge_memcg
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] enqueue_to_backlog
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] process_backlog
     0.20%  pace_http_gatew  libc.so.6            [.] clock_gettime
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] ttwu_queue_wakelist
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] skb_page_frag_refill
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_data_queue
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_event_data_recv
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] ktime_get
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] _find_first_bit
     0.18%  pace_http_gatew  libc.so.6            [.] 0x000000000016aae4
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] cubictcp_cong_avoid
     0.18%  pace_http_gatew  pace_http_gateway    [.] std::enable_if<is_constructible_v<pace::http::response, pace::http::response>, pace::http::response&>::type std::optional<pace::http::response>::emplace<pace::http::response>(pace::http::response&&) [clone .isra.0]
     0.18%  pace_http_gatew  libstdc++.so.6.0.33  [.] operator new(unsigned long)
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] cubictcp_cwnd_event_tx_start
     0.18%  pace_http_gatew  libc.so.6            [.] 0x000000000009ebfb
     0.18%  pace_http_gatew  pace_http_gateway    [.] pace::promise_base::operator delete(void*, unsigned long)
     0.18%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::consume_buffered_body(std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http::(anonymous namespace)::framing const&, pace::http::limits, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&) [clone .isra.0]
     0.18%  pace_http_gatew  libstdc++.so.6.0.33  [.] std::_Rb_tree_insert_and_rebalance(bool, std::_Rb_tree_node_base*, std::_Rb_tree_node_base*, std::_Rb_tree_node_base&)
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] validate_xmit_skb
     0.17%  pace_http_gatew  pace_http_gateway    [.] std::vector<pace::http::header_field, std::allocator<pace::http::header_field> >::_M_erase(__gnu_cxx::__normal_iterator<pace::http::header_field*, std::vector<pace::http::header_field, std::allocator<pace::http::header_field> > >, __gnu_cxx::__normal_iterator<pace::http::header_field*, std::vector<pace::http::header_field, std::allocator<pace::http::header_field> > >) [clone .isra.0]
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] ipv4_mtu
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] hook_socket_sendmsg
     0.17%  pace_http_gatew  pace_http_gateway    [.] pace::http::header_map::get(std::basic_string_view<char, std::char_traits<char> >) const
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] dst_release
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_skb_entail
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_established_options
     0.17%  pace_http_gatew  pace_http_gateway    [.] pace::http::header_field* std::__find_if<pace::http::header_field*, __gnu_cxx::__ops::_Iter_pred<pace::http::reverse_proxy::implementation::serve(std::shared_ptr<pace::http::reverse_proxy::implementation>, pace::http::request, pace::http::body_reader*, pace::http::body_writer*, bool*)::{lambda(pace::http::header_field const&)#3}> >(pace::http::header_field*, pace::http::header_field*, __gnu_cxx::__ops::_Iter_pred<pace::http::reverse_proxy::implementation::serve(std::shared_ptr<pace::http::reverse_proxy::implementation>, pace::http::request, pace::http::body_reader*, pace::http::body_writer*, bool*)::{lambda(pace::http::header_field const&)#3}>, std::random_access_iterator_tag)
     0.17%  pace_http_gatew  libc.so.6            [.] 0x000000000009a72e
     0.16%  pace_http_gatew  libc.so.6            [.] 0x00000000000a043d
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] lock_sock_nested
     0.16%  pace_http_gatew  libc.so.6            [.] 0x00000000000974ac
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] entry_SYSCALL_64_after_hwframe
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_current_mss
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] ep_send_events
     0.16%  pace_http_gatew  pace_http_gateway    [.] void pace::unique_function<void ()>::destroy_target<pace::cancellation_source::link(pace::cancellation_token)::{lambda()#1}>(pace::unique_function<void ()>::storage&)
     0.16%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::find_local_state(void const*)
     0.16%  pace_http_gatew  pace_http_gateway    [.] std::_Optional_payload_base<pace::http::(anonymous namespace)::parsed_request>::_M_reset() [clone .part.0]
     0.16%  pace_http_gatew  libc.so.6            [.] epoll_ctl
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] __memcg_slab_free_hook
     0.16%  pace_http_gatew  libc.so.6            [.] 0x000000000016b6b4
     0.16%  pace_http_gatew  pace_http_gateway    [.] pace::http::response::operator=(pace::http::response&&) [clone .isra.0]
     0.16%  pace_http_gatew  pace_http_gateway    [.] pace::http::response::response(pace::http::response&&)
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] ip_protocol_deliver_rcu
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] __mod_timer
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] raw_local_deliver
     0.15%  pace_http_gatew  pace_http_gateway    [.] std::enable_if<is_constructible_v<pace::http::response, pace::http::response>, pace::http::response&>::type std::optional<pace::http::response>::emplace<pace::http::response>(pace::http::response&&) [clone .isra.0]


#
# (Tip: System-wide collection from all CPUs: perf record -a)
#
