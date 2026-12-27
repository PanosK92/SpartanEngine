/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ===================
#include "pch.h"
#include "mcp_queue.h"
#include "mcp_commands.h"
#include "mcp_commands_common.h"
#include <condition_variable>
#include <deque>
#include <exception>
//==============================

namespace spartan
{
    namespace
    {
        struct McpJob
        {
            McpRequest request;
            std::string response;
            bool completed = false;
            // queued work is skipped after timeout, executing handlers cannot be preempted
            bool abandoned = false;
            std::mutex mutex;
            std::condition_variable completed_condition;
        };

        std::mutex queue_mutex;
        std::deque<std::shared_ptr<McpJob>> jobs;
        bool shutting_down = false;
        constexpr auto mcp_job_timeout = std::chrono::seconds(25);
    }

    void McpQueue::Initialize()
    {
        std::lock_guard<std::mutex> lock(queue_mutex);
        shutting_down = false;
    }

    std::string McpQueue::Submit(const McpRequest& request)
    {
        std::shared_ptr<McpJob> job = std::make_shared<McpJob>();
        job->request = request;

        {
            std::lock_guard<std::mutex> lock(queue_mutex);
            if (shutting_down)
            {
                return mcp_common::json_error("MCP is shutting down");
            }

            jobs.emplace_back(job);
        }

        std::unique_lock<std::mutex> lock(job->mutex);
        if (!job->completed_condition.wait_for(lock, mcp_job_timeout, [&job]() { return job->completed; }))
        {
            // callers must inspect state before retrying mutations because executing handlers may still finish
            job->abandoned = true;
            return mcp_common::json_error("engine did not answer within 25000ms");
        }

        return job->response;
    }

    void McpQueue::Tick()
    {
        std::deque<std::shared_ptr<McpJob>> jobs_to_execute;
        {
            std::lock_guard<std::mutex> lock(queue_mutex);
            jobs_to_execute.swap(jobs);
        }

        for (const std::shared_ptr<McpJob>& job : jobs_to_execute)
        {
            {
                std::lock_guard<std::mutex> lock(job->mutex);
                if (job->abandoned)
                {
                    continue;
                }
            }

            std::string response;
            try
            {
                response = ExecuteMcpCommand(job->request);
            }
            catch (const std::exception& exception)
            {
                response = mcp_common::json_error(exception.what());
            }
            catch (...)
            {
                response = mcp_common::json_error("command failed");
            }

            {
                std::lock_guard<std::mutex> lock(job->mutex);
                job->response  = response;
                job->completed = true;
            }
            job->completed_condition.notify_one();
        }
    }

    void McpQueue::Shutdown()
    {
        std::deque<std::shared_ptr<McpJob>> jobs_to_cancel;
        {
            std::lock_guard<std::mutex> lock(queue_mutex);
            shutting_down = true;
            jobs_to_cancel.swap(jobs);
        }

        for (const std::shared_ptr<McpJob>& job : jobs_to_cancel)
        {
            {
                std::lock_guard<std::mutex> lock(job->mutex);
                job->response  = mcp_common::json_error("MCP is shutting down");
                job->completed = true;
            }
            job->completed_condition.notify_one();
        }
    }
}
