# To display the perf.data header info, please use --header/--header-only options.
#
#
# Total Lost Samples: 0
#
# Samples: 33K of event 'cycles'
# Event count (approx.): 72911688548
#
# Overhead  Command          Shared Object        Symbol                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         
# ........  ...............  ...................  ..............................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................
#
     3.42%  pace_http_gatew  [kernel.kallsyms]    [k] entry_SYSRETQ_unsafe_stack
     1.77%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_ack
     1.66%  pace_http_gatew  [kernel.kallsyms]    [k] rep_movs_alternative
     1.23%  pace_http_gatew  [kernel.kallsyms]    [k] syscall_return_via_sysret
     1.16%  pace_http_gatew  [kernel.kallsyms]    [k] entry_SYSCALL_64
     1.08%  pace_http_gatew  libc.so.6            [.] malloc
     1.06%  pace_http_gatew  libc.so.6            [.] cfree
     1.06%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_sendmsg_locked
     1.03%  pace_http_gatew  pace_http_gateway    [.] pace::tcp::stream::read_impl(pace::tcp::stream::read_impl<false>(std::span<std::byte, 18446744073709551615ul>, bool)::_ZN4pace3tcp6stream9read_implILb0EEENS_4taskINSt11conditionalIXT_ENS_6resultImEEmE4typeEEESt4spanISt4byteLm18446744073709551615EEb.Frame*) [clone .actor]
     1.02%  pace_http_gatew  pace_http_gateway    [.] pace::gateway::reverse_proxy::implementation::serve(pace::gateway::reverse_proxy::implementation::serve(std::shared_ptr<pace::gateway::reverse_proxy::implementation>, pace::http::request, pace::http::body_reader*, pace::http::body_writer*, bool*)::_ZN4pace7gateway13reverse_proxy14implementation5serveESt10shared_ptrIS2_ENS_4http7requestEPNS5_11body_readerEPNS5_11body_writerEPb.Frame*) [clone .actor]
     1.02%  pace_http_gatew  [kernel.kallsyms]    [k] __tcp_transmit_skb
     1.00%  pace_http_gatew  [kernel.kallsyms]    [k] fdget
     0.96%  pace_http_gatew  [kernel.kallsyms]    [k] _raw_spin_lock_irqsave
     0.93%  pace_http_gatew  [kernel.kallsyms]    [k] do_epoll_ctl_file
     0.90%  pace_http_gatew  pace_http_gateway    [.] pace::http::request::request(pace::http::request&&)
     0.85%  pace_http_gatew  pace_http_gateway    [.] pace::http1::(anonymous namespace)::parse_framing(pace::http::header_map const&, std::basic_string_view<char, std::char_traits<char> >, bool, bool)
     0.85%  pace_http_gatew  pace_http_gateway    [.] pace::http1::(anonymous namespace)::read_head(pace::http1::(anonymous namespace)::read_head<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http1::limits, bool*, bool*)::_ZN4pace5http112_GLOBAL__N_19read_headINS_3tcp6streamEEENS_4taskISt8optionalISt17basic_string_viewIcSt11char_traitsIcEEEEERT_RNSt7__cxx1112basic_stringIcS9_SaIcEEENS0_6limitsEPbSL_.Frame*) [clone .actor]
     0.80%  pace_http_gatew  pace_http_gateway    [.] pace::http1::(anonymous namespace)::read_response(pace::http1::(anonymous namespace)::read_response<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http1::limits, std::basic_string_view<char, std::char_traits<char> >, bool, bool*, std::function<pace::task<void> (pace::http::response const&)> const&)::_ZN4pace5http112_GLOBAL__N_113read_responseINS_3tcp6streamEEENS_4taskINS_4http8responseEEERT_RNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEENS0_6limitsESt17basic_string_viewIcSE_EbPbRKSt8functionIFNS5_IvEERKS7_EE.Frame*) [clone .actor]
     0.78%  pace_http_gatew  [vdso]               [.] 0x000000000000092e
     0.78%  pace_http_gatew  [kernel.kallsyms]    [k] __raw_callee_save___pv_queued_spin_unlock
     0.77%  pace_http_gatew  pace_http_gateway    [.] pace::gateway::(anonymous namespace)::strip_headers(pace::http::header_map&, bool, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >*)
     0.73%  pace_http_gatew  [kernel.kallsyms]    [k] skb_defer_free_flush
     0.70%  pace_http_gatew  pace_http_gateway    [.] pace::http1::(anonymous namespace)::read_request_head(pace::http1::(anonymous namespace)::read_request_head<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http1::limits, bool&)::_ZN4pace5http112_GLOBAL__N_117read_request_headINS_3tcp6streamEEENS_4taskISt8optionalINS1_14parsed_requestEEEERT_RNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEENS0_6limitsERb.Frame*) [clone .actor]
     0.67%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_rcv_established
     0.67%  pace_http_gatew  pace_http_gateway    [.] pace::http1::(anonymous namespace)::serve_stream(pace::http1::(anonymous namespace)::serve_stream<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http1::(anonymous namespace)::parsed_request&, std::function<pace::task<void> (pace::http::request, pace::http::body_reader&, pace::http::body_writer&)> const&, pace::http1::limits, std::optional<unsigned long>, bool, bool&, pace::http1::(anonymous namespace)::phase_deadline&, std::optional<std::chrono::duration<long, std::ratio<1l, 1000l> > >, pace::http::drain_signal const*)::_ZN4pace5http112_GLOBAL__N_112serve_streamINS_3tcp6streamEEENS_4taskIbEERT_RNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEERNS1_14parsed_requestERKSt8functionIFNS5_IvEENS_4http7requestERNSK_11body_readerERNSK_11body_writerEEENS0_6limitsESt8optionalImEbRbRNS1_14phase_deadlineESV_INSt6chrono8durationIlSt5ratioILl1ELl1000EEEEEPKNSK_12drain_signalE.Frame*) [clone .actor]
     0.62%  pace_http_gatew  pace_http_gateway    [.] pace::http1::header_scan::parse_fields(pace::http::header_map&, std::basic_string_view<char, std::char_traits<char> >, unsigned long)
     0.62%  pace_http_gatew  [kernel.kallsyms]    [k] ip_finish_output2
     0.60%  pace_http_gatew  [kernel.kallsyms]    [k] select_task_rq_fair
     0.59%  pace_http_gatew  [kernel.kallsyms]    [k] native_write_msr
     0.58%  pace_http_gatew  [kernel.kallsyms]    [k] skb_release_data
     0.58%  pace_http_gatew  pace_http_gateway    [.] pace::gateway::reverse_proxy::implementation::serve_stream(pace::gateway::reverse_proxy::implementation::serve_stream(std::shared_ptr<pace::gateway::reverse_proxy::implementation>, pace::http::request, pace::http::body_reader&, pace::http::body_writer&)::_ZN4pace7gateway13reverse_proxy14implementation12serve_streamESt10shared_ptrIS2_ENS_4http7requestERNS5_11body_readerERNS5_11body_writerE.Frame*) [clone .actor]
     0.57%  pace_http_gatew  pace_http_gateway    [.] pace::http1::(anonymous namespace)::parse_field(std::basic_string_view<char, std::char_traits<char> >)
     0.56%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::on_cancel(pace::cancellation_token, pace::unique_function<void (std::error_code)>)
     0.56%  pace_http_gatew  [kernel.kallsyms]    [k] clear_highpages_kasan_tagged
     0.55%  pace_http_gatew  pace_http_gateway    [.] pace::tcp::stream::write_impl(pace::tcp::stream::write_impl<false>(std::span<std::byte const, 18446744073709551615ul>)::_ZN4pace3tcp6stream10write_implILb0EEENS_4taskINSt11conditionalIXT_ENS_6resultIvEEvE4typeEEESt4spanIKSt4byteLm18446744073709551615EE.Frame*) [clone .actor]
     0.55%  pace_http_gatew  pace_http_gateway    [.] pace::http1::(anonymous namespace)::process_connection(pace::http1::(anonymous namespace)::process_connection<pace::tcp::stream, pace::http::handler>(pace::tcp::stream&, pace::http::handler const&, pace::http1::server_options const&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >, pace::deadline, pace::http::drain_signal*)::_ZN4pace5http112_GLOBAL__N_118process_connectionINS_3tcp6streamENS_4http7handlerEEENS_4taskIvEERT_RKT0_RKNS0_14server_optionsENSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEENS_8deadlineEPNS5_12drain_signalE.Frame*) [clone .actor]
     0.55%  pace_http_gatew  pace_http_gateway    [.] pace::cancellation_registration::~cancellation_registration()
     0.53%  pace_http_gatew  pace_http_gateway    [.] pace::http1::(anonymous namespace)::valid_token(std::basic_string_view<char, std::char_traits<char> >)
     0.52%  pace_http_gatew  [vdso]               [.] __vdso_clock_gettime
     0.52%  pace_http_gatew  [kernel.kallsyms]    [k] __netif_receive_skb_core.constprop.0
     0.51%  pace_http_gatew  [kernel.kallsyms]    [k] pvclock_clocksource_read_nowd
     0.50%  pace_http_gatew  pace_http_gateway    [.] pace::gateway::(anonymous namespace)::strip_headers(pace::http::header_map&, bool, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >*)::{lambda(pace::http::header_field const&)#1}::operator()(pace::http::header_field const&) const
     0.50%  pace_http_gatew  [kernel.kallsyms]    [k] ep_poll_callback
     0.49%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::run_loop()
     0.49%  pace_http_gatew  pace_http_gateway    [.] pace::http1::(anonymous namespace)::encode_response(pace::http::response const&, bool, bool, bool, std::optional<unsigned long>, bool) [clone .isra.0]
     0.49%  pace_http_gatew  [kernel.kallsyms]    [k] net_rx_action
     0.49%  pace_http_gatew  pace_http_gateway    [.] pace::gateway::reverse_proxy::implementation::exchange(pace::gateway::reverse_proxy::implementation::exchange(pace::gateway::reverse_proxy::implementation::worker_state&, unsigned long, pace::http::request const&, std::function<pace::task<void> (pace::http::response const&)> const&)::_ZN4pace7gateway13reverse_proxy14implementation8exchangeERNS2_12worker_stateEmRKNS_4http7requestERKSt8functionIFNS_4taskIvEERKNS5_8responseEEE.Frame*) [clone .actor]
     0.48%  pace_http_gatew  libstdc++.so.6.0.33  [.] std::_Rb_tree_rebalance_for_erase(std::_Rb_tree_node_base*, std::_Rb_tree_node_base&)
     0.47%  pace_http_gatew  [kernel.kallsyms]    [k] __memcg_slab_post_alloc_hook
     0.46%  pace_http_gatew  [kernel.kallsyms]    [k] __dev_queue_xmit
     0.46%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_write_xmit
     0.45%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::arm(pace::io_context::io_awaiter&, std::__n4861::coroutine_handle<void>)
     0.45%  pace_http_gatew  [kernel.kallsyms]    [k] kmem_cache_alloc_node_noprof
     0.45%  pace_http_gatew  pace_http_gateway    [.] pace::detail::scoped_operation(pace::detail::scoped_operation<pace::with_options<pace::http::response>(pace::operation_options, pace::task<pace::http::response>)::{lambda()#1}>(pace::with_options<pace::http::response>(pace::operation_options, pace::task<pace::http::response>)::{lambda()#1}, pace::operation_options)::_ZN4pace6detail16scoped_operationIZNS_12with_optionsINS_4http8responseEEEDaNS_17operation_optionsENS_4taskIT_EEEUlvE_EENS6_INS_12entry_access11task_resultIDTclsrSA_6invokecl7declvalIRS7_EEclL_ZSt7declvalIRNS_10io_contextEEDTcl9__declvalIS7_ELi0EEEvEEEEE4typeEEES7_S5_.Frame*) [clone .actor]
     0.44%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_v4_rcv
     0.44%  pace_http_gatew  pace_http_gateway    [.] pace::http1::(anonymous namespace)::serve_stream<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http1::(anonymous namespace)::parsed_request&, std::function<pace::task<void> (pace::http::request, pace::http::body_reader&, pace::http::body_writer&)> const&, pace::http1::limits, std::optional<unsigned long>, bool, bool&, pace::http1::(anonymous namespace)::phase_deadline&, std::optional<std::chrono::duration<long, std::ratio<1l, 1000l> > >, pace::http::drain_signal const*)::{lambda(pace::http::response, std::optional<unsigned long>, bool)#1}::operator()(pace::http1::(anonymous namespace)::serve_stream<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http1::(anonymous namespace)::parsed_request&, std::function<pace::task<void> (pace::http::request, pace::http::body_reader&, pace::http::body_writer&)> const&, pace::http1::limits, std::optional<unsigned long>, bool, bool&, pace::http1::(anonymous namespace)::phase_deadline&, std::optional<std::chrono::duration<long, std::ratio<1l, 1000l> > >, pace::http::drain_signal const*)::{lambda(pace::http::response, std::optional<unsigned long>, bool)#1}::operator()(pace::http::response, std::optional<unsigned long>, bool) const::_ZZN4pace5http112_GLOBAL__N_112serve_streamINS_3tcp6streamEEENS_4taskIbEERT_RNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEERNS1_14parsed_requestERKSt8functionIFNS5_IvEENS_4http7requestERNSK_11body_readerERNSK_11body_writerEEENS0_6limitsESt8optionalImEbRbRNS1_14phase_deadlineESV_INSt6chrono8durationIlSt5ratioILl1ELl1000EEEEEPKNSK_12drain_signalEENKUlNSK_8responseESW_bE_clES19_SW_b.Frame*) [clone .actor]
     0.43%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::cancellation_handle::cancel()
     0.43%  pace_http_gatew  [kernel.kallsyms]    [k] memset_orig
     0.42%  pace_http_gatew  [kernel.kallsyms]    [k] __inet_lookup_established
     0.42%  pace_http_gatew  [kernel.kallsyms]    [k] aa_inet_msg_perm
     0.41%  pace_http_gatew  pace_http_gateway    [.] pace::cancellation_token::error() const
     0.40%  pace_http_gatew  [kernel.kallsyms]    [k] kmem_cache_alloc_noprof
     0.39%  pace_http_gatew  [kernel.kallsyms]    [k] __wake_up_common
     0.38%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::append(char const*)
     0.38%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_ack_update_rtt
     0.37%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_recvmsg_locked
     0.36%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::timer_handle::cancel()
     0.36%  pace_http_gatew  [kernel.kallsyms]    [k] __sys_sendto
     0.35%  pace_http_gatew  pace_http_gateway    [.] pace::detail::promise_base::operator delete(void*, unsigned long)
     0.35%  pace_http_gatew  libc.so.6            [.] 0x000000000009ebfb
     0.35%  pace_http_gatew  pace_http_gateway    [.] pace::detail::promise_base::operator new(unsigned long)
     0.34%  pace_http_gatew  pace_http_gateway    [.] pace::http::request::~request()
     0.34%  pace_http_gatew  [kernel.kallsyms]    [k] cubictcp_acked
     0.33%  pace_http_gatew  [kernel.kallsyms]    [k] mod_memcg_state
     0.32%  pace_http_gatew  [kernel.kallsyms]    [k] skb_clone
     0.32%  pace_http_gatew  pace_http_gateway    [.] pace::task<void> std::__invoke_impl<pace::task<void>, pace::gateway::reverse_proxy::as_handler() const::{lambda(pace::http::request, pace::http::body_reader&, pace::http::body_writer&)#1}&, pace::http::request, pace::http::body_reader&, pace::http::body_writer&>(std::__invoke_other, pace::gateway::reverse_proxy::as_handler() const::{lambda(pace::http::request, pace::http::body_reader&, pace::http::body_writer&)#1}&, pace::http::request&&, pace::http::body_reader&, pace::http::body_writer&) [clone .isra.0]
     0.31%  pace_http_gatew  [kernel.kallsyms]    [k] sock_def_readable
     0.31%  pace_http_gatew  [kernel.kallsyms]    [k] __skb_datagram_iter
     0.30%  pace_http_gatew  [kernel.kallsyms]    [k] __rcu_read_unlock
     0.30%  pace_http_gatew  [kernel.kallsyms]    [k] sock_poll
     0.30%  pace_http_gatew  [kernel.kallsyms]    [k] sk_filter_trim_cap
     0.30%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::append(char const*, unsigned long)
     0.30%  pace_http_gatew  [kernel.kallsyms]    [k] __virt_addr_valid
     0.30%  pace_http_gatew  [kernel.kallsyms]    [k] __smp_call_single_queue
     0.30%  pace_http_gatew  pace_http_gateway    [.] pace::http::response::operator=(pace::http::response&&) [clone .isra.0]
     0.29%  pace_http_gatew  libstdc++.so.6.0.33  [.] std::_Rb_tree_insert_and_rebalance(bool, std::_Rb_tree_node_base*, std::_Rb_tree_node_base*, std::_Rb_tree_node_base&)
     0.29%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::call_at(std::chrono::time_point<std::chrono::_V2::steady_clock, std::chrono::duration<long, std::ratio<1l, 1000000000l> > >, pace::unique_function<void ()>)
     0.29%  pace_http_gatew  [kernel.kallsyms]    [k] __list_del_entry_valid_or_report
     0.29%  pace_http_gatew  [kernel.kallsyms]    [k] __sys_recvfrom
     0.29%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::_M_replace(unsigned long, unsigned long, char const*, unsigned long)
     0.29%  pace_http_gatew  [kernel.kallsyms]    [k] try_charge_memcg
     0.28%  pace_http_gatew  pace_http_gateway    [.] pace::task<pace::http::response>::awaiter::await_resume()
     0.28%  pace_http_gatew  pace_http_gateway    [.] pace::http::buffered_response_start::buffered_response_start<pace::http1::(anonymous namespace)::serve_stream<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http1::(anonymous namespace)::parsed_request&, std::function<pace::task<void> (pace::http::request, pace::http::body_reader&, pace::http::body_writer&)> const&, pace::http1::limits, std::optional<unsigned long>, bool, bool&, pace::http1::(anonymous namespace)::phase_deadline&, std::optional<std::chrono::duration<long, std::ratio<1l, 1000l> > >, pace::http::drain_signal const*)::{lambda(pace::http::response, std::optional<unsigned long>, bool)#1}>(pace::tcp::stream&)::{lambda(void*, pace::http::response&&, std::optional<unsigned long>, bool)#1}::operator()(void*, pace::http::response&&, std::optional<unsigned long>, bool) const [clone .constprop.0]
     0.28%  pace_http_gatew  pace_http_gateway    [.] pace::http::response::~response()
     0.28%  pace_http_gatew  [kernel.kallsyms]    [k] do_syscall_64
     0.28%  pace_http_gatew  [kernel.kallsyms]    [k] _raw_spin_lock
     0.27%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_poll
     0.27%  pace_http_gatew  [kernel.kallsyms]    [k] ip_output
     0.27%  pace_http_gatew  pace_http_gateway    [.] pace::http1::basic_connection<pace::tcp::stream>::send_impl(pace::http1::basic_connection<pace::tcp::stream>::send_impl(pace::http::request const&, bool*, std::function<pace::task<void> (pace::http::response const&)> const&)::_ZN4pace5http116basic_connectionINS_3tcp6streamEE9send_implERKNS_4http7requestEPbRKSt8functionIFNS_4taskIvEERKNS5_8responseEEE.Frame*) [clone .actor]
     0.26%  pace_http_gatew  [kernel.kallsyms]    [k] x64_sys_call
     0.26%  pace_http_gatew  [kernel.kallsyms]    [k] entry_SYSCALL_64_safe_stack
     0.26%  pace_http_gatew  libc.so.6            [.] clock_gettime
     0.26%  pace_http_gatew  [kernel.kallsyms]    [k] handle_softirqs
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] _raw_spin_lock_irq
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] __check_object_size
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] ttwu_queue_wakelist
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] ip_rcv_finish_core
     0.25%  pace_http_gatew  pace_http_gateway    [.] pace::http1::(anonymous namespace)::encode_request(pace::http::request const&, bool)
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] __ip_queue_xmit
     0.24%  pace_http_gatew  pace_http_gateway    [.] pace::ascii::iequals(std::basic_string_view<char, std::char_traits<char> >, std::basic_string_view<char, std::char_traits<char> >)
     0.24%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::stopped() const
     0.23%  pace_http_gatew  [kernel.kallsyms]    [k] ip_rcv_core
     0.23%  pace_http_gatew  libc.so.6            [.] 0x000000000016aae4
     0.23%  pace_http_gatew  [kernel.kallsyms]    [k] try_to_wake_up
     0.23%  pace_http_gatew  libc.so.6            [.] 0x000000000016e35d
     0.23%  pace_http_gatew  libc.so.6            [.] 0x000000000009eb09
     0.23%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_current_mss
     0.23%  pace_http_gatew  [kernel.kallsyms]    [k] __rcu_read_lock
     0.22%  pace_http_gatew  [kernel.kallsyms]    [k] x2apic_send_IPI
     0.22%  pace_http_gatew  pace_http_gateway    [.] pace::gateway::(anonymous namespace)::sanitize_trailers(pace::http::header_map&)
     0.22%  pace_http_gatew  libc.so.6            [.] 0x000000000009eda5
     0.22%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_update_pacing_rate
     0.22%  pace_http_gatew  [kernel.kallsyms]    [k] skb_page_frag_refill
     0.21%  pace_http_gatew  [kernel.kallsyms]    [k] kvm_clock_get_cycles
     0.21%  pace_http_gatew  [kernel.kallsyms]    [k] process_backlog
     0.21%  pace_http_gatew  [kernel.kallsyms]    [k] raw_local_deliver
     0.21%  pace_http_gatew  pace_http_gateway    [.] pace::http::response::response(pace::http::response&&)
     0.21%  pace_http_gatew  pace_http_gateway    [.] pace::http1::(anonymous namespace)::validate_output_field(pace::http::header_field const&)
     0.21%  pace_http_gatew  [kernel.kallsyms]    [k] lock_sock_nested
     0.21%  pace_http_gatew  [kernel.kallsyms]    [k] enqueue_to_backlog
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_event_new_data_sent
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] skb_attempt_defer_free
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_established_options
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] validate_xmit_skb
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] kmem_cache_free
     0.20%  pace_http_gatew  pace_http_gateway    [.] pace::http::multiplex_fields::valid_authority(std::basic_string_view<char, std::char_traits<char> >)
     0.19%  pace_http_gatew  libc.so.6            [.] 0x000000000009ec26
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] ip_finish_output
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] ip_protocol_deliver_rcu
     0.19%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::find(char const*, unsigned long, unsigned long) const [clone .isra.0]
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] __pv_queued_spin_lock_slowpath
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] ktime_get
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] dev_hard_start_xmit
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] __memcg_slab_free_hook
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_event_data_recv
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] __mod_timer
     0.18%  pace_http_gatew  libc.so.6            [.] __send
     0.18%  pace_http_gatew  pace_http_gateway    [.] pace::http::header_map::get(std::basic_string_view<char, std::char_traits<char> >) const
     0.18%  pace_http_gatew  libc.so.6            [.] 0x000000000009eb1d
     0.18%  pace_http_gatew  pace_http_gateway    [.] pace::task<std::optional<std::basic_string_view<char, std::char_traits<char> > > > pace::http1::(anonymous namespace)::read_head<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http1::limits, bool*, bool*)
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] cpus_share_cache
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] _find_first_bit
     0.18%  pace_http_gatew  pace_http_gateway    [.] std::_Sp_counted_base<(__gnu_cxx::_Lock_policy)2>::_M_release()
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] loopback_xmit
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_data_queue
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] sock_rfree
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] __account_obj_stock
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_send_delayed_ack
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_skb_entail
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_schedule_loss_probe
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] choose_idle_cpu
     0.17%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::to_string(unsigned int)
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_queue_rcv
     0.16%  pace_http_gatew  pace_http_gateway    [.] pace::cancellation_registration::cancellation_registration(pace::cancellation_token const&, pace::unique_function<void ()>)
     0.16%  pace_http_gatew  libstdc++.so.6.0.33  [.] operator new(unsigned long)
     0.16%  pace_http_gatew  pace_http_gateway    [.] std::from_chars_result std::from_chars<unsigned int, 0>(char const*, char const*, unsigned int&, int)
     0.16%  pace_http_gatew  libstdc++.so.6.0.33  [.] std::_V2::system_category()
     0.16%  pace_http_gatew  libc.so.6            [.] pthread_mutex_lock
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] do_softirq.part.0
     0.16%  pace_http_gatew  libc.so.6            [.] 0x000000000016b6c3
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_inbound_hash
     0.15%  pace_http_gatew  libstdc++.so.6.0.33  [.] operator delete(void*)
     0.15%  pace_http_gatew  [kernel.kallsyms]    [k] __alloc_skb
     0.15%  pace_http_gatew  [kernel.kallsyms]    [k] ep_item_poll.isra.0
     0.15%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_wfree
     0.15%  pace_http_gatew  libc.so.6            [.] 0x00000000000a01d0


#
# (Tip: Sample related events with: perf record -e '{cycles,instructions}:S')
#
